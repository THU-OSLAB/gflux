//! Hardware address spaces for the real Linux guest, independent of workers.
//!
//! Linux owns COW/VM policy and lends its software PGD for checked reads. r0
//! owns hardware roots and intermediate tables; application mappings never
//! modify the common kernel template. Only the fixed bootstrap layout is
//! admitted here, not arbitrary host or guest physical frames.

use core::cell::UnsafeCell;
use core::ops::{Deref, DerefMut};
use core::ptr::{copy_nonoverlapping, read_volatile, write_bytes, write_volatile};
use core::sync::atomic::{AtomicBool, Ordering, compiler_fence};

use gflux_r0::address_space::{AddressSpaceHandle, AddressSpaceTable};
use gflux_r0::layout::physical_pointer;
use gflux_r0::linux_mm::{self, *};
use gflux_r0::mpk::{GFLUX_DATA_PKEY, GFLUX_KERNEL_PKEY, ProtectionKey, pte_with_key};

const MAX_SPACES: usize = 64;
const MAX_SYNC_PAGES: usize = ENTRIES;
// Disjoint from loader tables (40..42 MiB), Linux image (64..128 MiB), and
// instance buddy pages (128..192 MiB). Every frame stays supervisor-only.
const TABLE_START: u64 = 42 * 1024 * 1024;
const TABLE_END: u64 = 64 * 1024 * 1024;
const TABLE_COUNT: usize = ((TABLE_END - TABLE_START) / PAGE_SIZE) as usize;
const BITMAP_WORDS: usize = TABLE_COUNT.div_ceil(u64::BITS as usize);
const MEMORY: InstanceMemory = InstanceMemory {
    start: 128 * 1024 * 1024,
    end: 192 * 1024 * 1024,
};
const EINVAL: i64 = -22;
const EPERM: i64 = -1;
const ENOMEM: i64 = -12;
const ESTALE: i64 = -116;
const EBUSY: i64 = -16;

#[derive(Clone, Copy, PartialEq, Eq)]
struct RewriteRange {
    start: u64,
    end: u64,
}

impl RewriteRange {
    fn contains(self, address: u64) -> bool {
        address >= self.start && address < self.end
    }
}

struct State {
    spaces: AddressSpaceTable<MAX_SPACES>,
    software_roots: [u64; MAX_SPACES],
    active: [u64; super::MAX_CPUS],
    allocated: [u64; BITMAP_WORDS],
    rewrite: [Option<RewriteRange>; MAX_SPACES],
}

impl State {
    const fn new() -> Self {
        Self {
            spaces: AddressSpaceTable::new(),
            software_roots: [0; MAX_SPACES],
            active: [0; super::MAX_CPUS],
            allocated: [0; BITMAP_WORDS],
            rewrite: [None; MAX_SPACES],
        }
    }

    fn allocate_table(&mut self) -> Result<u64, i64> {
        for (word_index, word) in self.allocated.iter_mut().enumerate() {
            let bit = word.trailing_ones() as usize;
            if bit == u64::BITS as usize {
                continue;
            }
            let index = word_index * u64::BITS as usize + bit;
            if index >= TABLE_COUNT {
                break;
            }
            *word |= 1_u64 << bit;
            let frame = TABLE_START + index as u64 * PAGE_SIZE;
            unsafe { write_bytes(physical_pointer::<u8>(frame), 0, PAGE_SIZE as usize) };
            return Ok(frame);
        }
        Err(ENOMEM)
    }

    fn free_table(&mut self, frame: u64) {
        assert!((TABLE_START..TABLE_END).contains(&frame) && frame.is_multiple_of(PAGE_SIZE));
        let index = ((frame - TABLE_START) / PAGE_SIZE) as usize;
        let word = &mut self.allocated[index / u64::BITS as usize];
        let mask = 1_u64 << (index % u64::BITS as usize);
        assert!(*word & mask != 0, "double free of r0 page table");
        *word &= !mask;
    }

    fn authorize(&self, owner: u64, raw: u64) -> Result<AddressSpaceHandle, i64> {
        let handle = AddressSpaceHandle::from_raw(raw).ok_or(ESTALE)?;
        if owner == 0 || self.spaces.owner(handle).map_err(|_| ESTALE)? != owner {
            return Err(EPERM);
        }
        Ok(handle)
    }

    fn create(&mut self, owner: u64, software_root: u64) -> Result<u64, i64> {
        if owner == 0 || !MEMORY.contains_frame(software_root) {
            return Err(EINVAL);
        }
        let root = self.allocate_table()?;
        let low_pdpt = match self.allocate_table() {
            Ok(frame) => frame,
            Err(error) => {
                self.free_table(root);
                return Err(error);
            }
        };
        let low_pd = match self.allocate_table() {
            Ok(frame) => frame,
            Err(error) => {
                self.free_table(low_pdpt);
                self.free_table(root);
                return Err(error);
            }
        };
        // Infrastructure PML4 entries are shared. Both low directories are
        // private so runtime and ordinary low ELF mappings cannot alter the
        // template or another mm. Boot probes stay in the template, not in
        // application roots; Linux exception entry no longer needs them.
        unsafe {
            copy_nonoverlapping(
                physical_pointer::<u64>(super::image::kernel_root()),
                physical_pointer::<u64>(root),
                ENTRIES,
            );
            let template_low = read_entry(root, 0) & HW_ADDRESS_MASK;
            copy_nonoverlapping(
                physical_pointer::<u64>(template_low),
                physical_pointer::<u64>(low_pdpt),
                ENTRIES,
            );
            write_entry(root, 0, low_pdpt | HW_TABLE_FLAGS);
            let template_pd = read_entry(low_pdpt, 0) & HW_ADDRESS_MASK;
            copy_nonoverlapping(
                physical_pointer::<u64>(template_pd),
                physical_pointer::<u64>(low_pd),
                ENTRIES,
            );
            assert_eq!(
                read_entry(low_pd, 0),
                0,
                "low bootstrap alias is still live"
            );
            for index in 0..ENTRIES {
                if !gflux_r0::layout::linux_shared_address((index as u64) << PMD_SHIFT) {
                    write_entry(low_pd, index, 0);
                }
            }
            write_entry(low_pdpt, 0, low_pd | HW_TABLE_FLAGS);
        }
        let handle = match self.spaces.create(owner, root) {
            Ok(handle) => handle,
            Err(_) => {
                self.free_table(low_pd);
                self.free_table(low_pdpt);
                self.free_table(root);
                return Err(ENOMEM);
            }
        };
        self.software_roots[usize::from(handle.slot)] = software_root;
        self.rewrite[usize::from(handle.slot)] = None;
        Ok(handle.to_raw())
    }

    fn switch(&mut self, owner: u64, vcpu: u8, raw: u64) -> Result<(), i64> {
        let index = usize::from(vcpu);
        let previous = self.active[index];
        if previous == raw {
            if raw != 0 {
                self.authorize(owner, raw)?;
            }
            return Ok(());
        }
        let root = if raw == 0 {
            super::image::kernel_root()
        } else {
            let handle = self.authorize(owner, raw)?;
            self.spaces.activate(handle, vcpu).map_err(|_| ESTALE)?
        };
        unsafe { super::tlb::activate_root(root) };
        self.active[index] = raw;
        if previous != 0 {
            let old = AddressSpaceHandle::from_raw(previous).expect("private mm handle corrupt");
            self.spaces
                .deactivate(old, vcpu)
                .expect("old CR3 remained active");
        }
        Ok(())
    }

    fn destroy(&mut self, owner: u64, raw: u64) -> Result<(), i64> {
        let handle = self.authorize(owner, raw)?;
        let root = self.spaces.root(handle).map_err(|_| ESTALE)?;
        self.spaces.destroy(handle).map_err(|_| EBUSY)?;
        self.software_roots[usize::from(handle.slot)] = 0;
        self.rewrite[usize::from(handle.slot)] = None;
        self.free_tree(root, PGD_SHIFT, 0);
        Ok(())
    }

    /// Skip borrowed infrastructure entries during both clearing and freeing.
    /// For all other entries this module alone can publish child-table frames.
    fn borrowed(shift: u32, prefix: u64, index: usize) -> bool {
        (shift == PGD_SHIFT
            && (index >= (USER_END >> PGD_SHIFT) as usize
                || ((VMALLOC_START >> PGD_SHIFT)..(VMALLOC_END >> PGD_SHIFT))
                    .contains(&(index as u64))))
            || (shift == PUD_SHIFT && prefix == 0 && index == (MMIO_START >> PUD_SHIFT) as usize)
            || (shift == PMD_SHIFT
                && prefix == 0
                && gflux_r0::layout::linux_shared_address((index as u64) << PMD_SHIFT))
    }

    fn free_tree(&mut self, table: u64, shift: u32, prefix: u64) {
        if shift != PAGE_SHIFT {
            for index in 0..ENTRIES {
                if Self::borrowed(shift, prefix, index) {
                    continue;
                }
                let entry = unsafe { read_entry(table, index) };
                if entry & HW_PRESENT != 0 {
                    assert!(entry & HW_HUGE == 0);
                    self.free_tree(
                        entry & HW_ADDRESS_MASK,
                        shift - INDEX_BITS,
                        prefix | ((index as u64) << shift),
                    );
                }
            }
        }
        self.free_table(table);
    }

    fn leaf_slot(
        &mut self,
        root: u64,
        address: u64,
        create: bool,
    ) -> Result<Option<*mut u64>, i64> {
        let mut table = root;
        for shift in [PGD_SHIFT, PUD_SHIFT, PMD_SHIFT] {
            let index = ((address >> shift) & INDEX_MASK) as usize;
            let mut entry = unsafe { read_entry(table, index) };
            if entry & HW_PRESENT == 0 {
                if !create {
                    return Ok(None);
                }
                entry = self.allocate_table()? | HW_TABLE_FLAGS;
                compiler_fence(Ordering::Release);
                unsafe { write_entry(table, index, entry) };
            }
            // The admitted address range cannot select a borrowed PD or a
            // kernel PML4 entry. Tables here are always r0-owned base pages.
            assert!(entry & HW_HUGE == 0);
            table = entry & HW_ADDRESS_MASK;
            assert!((TABLE_START..TABLE_END).contains(&table));
        }
        Ok(Some(unsafe {
            physical_pointer::<u64>(table).add(((address >> PAGE_SHIFT) & INDEX_MASK) as usize)
        }))
    }

    fn changed(&self, handle: AddressSpaceHandle, vcpu: u8) {
        let active = self.spaces.active_vcpus(handle).expect("live mm");
        let transaction = self
            .spaces
            .page_table_changed(handle, vcpu)
            .expect("serialized mm mutation");
        super::smp::synchronize_mappings(active);
        for cpu in 0..super::MAX_CPUS {
            if transaction.targets & (1_u64 << cpu) != 0 {
                self.spaces
                    .acknowledge_tlb(handle, cpu as u8, transaction.generation)
                    .expect("completed shootdown");
            }
        }
    }

    fn sync(
        &mut self,
        owner: u64,
        vcpu: u8,
        raw: u64,
        address: u64,
        pages: u64,
    ) -> Result<(), i64> {
        let handle = self.authorize(owner, raw)?;
        if pages == 0
            || pages > MAX_SYNC_PAGES as u64
            || !user_range_valid(address, pages * PAGE_SIZE)
        {
            return Err(EINVAL);
        }
        let root = self.spaces.root(handle).map_err(|_| ESTALE)?;
        let software_root = self.software_roots[usize::from(handle.slot)];
        let rewrite = self.rewrite[usize::from(handle.slot)];
        let mut leaves = [0_u64; MAX_SYNC_PAGES];
        // Validate the entire batch before publishing any leaf. Allocation can
        // retain empty intermediate tables on failure, but never a partial set
        // of new permissions or frame substitutions.
        for (index, leaf) in leaves.iter_mut().take(pages as usize).enumerate() {
            *leaf = linux_mm::read_leaf(
                MEMORY,
                software_root,
                address + index as u64 * PAGE_SIZE,
                |slot| Some(unsafe { read_volatile(physical_pointer::<u64>(slot)) }),
            )
            .map_err(|_| EPERM)?;
            if *leaf != 0 {
                let key = if rewrite
                    .is_some_and(|range| range.contains(address + index as u64 * PAGE_SIZE))
                {
                    GFLUX_KERNEL_PKEY
                } else {
                    GFLUX_DATA_PKEY
                };
                *leaf = pte_with_key(*leaf, key);
            }
        }
        for (index, leaf) in leaves.iter().take(pages as usize).enumerate() {
            self.leaf_slot(root, address + index as u64 * PAGE_SIZE, *leaf != 0)?;
        }
        let mut needs_invalidation = false;
        for (index, leaf) in leaves.iter().take(pages as usize).enumerate() {
            if let Some(slot) = self.leaf_slot(root, address + index as u64 * PAGE_SIZE, false)? {
                let old = unsafe { read_volatile(slot) };
                if old & !(HW_ACCESSED | HW_DIRTY) == *leaf {
                    continue;
                }
                needs_invalidation |= old & HW_PRESENT != 0;
                unsafe { write_volatile(slot, *leaf) };
            }
        }
        // Intel SDM 4.10.4.3: P=0 -> P=1 needs no invalidation, provided
        // earlier removals were flushed. invalidate() waits before releasing
        // this lock, so a new fault mapping does not flush the whole TLB.
        if needs_invalidation {
            self.changed(handle, vcpu);
        }
        Ok(())
    }

    // Walk populated subtrees, not every page in a potentially sparse range.
    // None performs the admission pass: no executable alias may survive the
    // start of a rewrite. A key performs the infallible publication pass.
    fn rekey_tree(
        table: u64,
        shift: u32,
        prefix: u64,
        range: RewriteRange,
        key: Option<ProtectionKey>,
    ) -> Result<bool, i64> {
        let mut changed = false;
        for index in 0..ENTRIES {
            let address = prefix | ((index as u64) << shift);
            if address >= range.end
                || address + (1_u64 << shift) <= range.start
                || Self::borrowed(shift, prefix, index)
            {
                continue;
            }
            let entry = unsafe { read_entry(table, index) };
            if entry & HW_PRESENT == 0 {
                continue;
            }
            if shift == PAGE_SHIFT {
                if let Some(key) = key {
                    let next = pte_with_key(entry, key);
                    if next != entry {
                        unsafe { write_entry(table, index, next) };
                        changed = true;
                    }
                } else if entry & HW_NX == 0 {
                    return Err(EPERM);
                }
            } else {
                assert!(entry & HW_HUGE == 0);
                changed |= Self::rekey_tree(
                    entry & HW_ADDRESS_MASK,
                    shift - INDEX_BITS,
                    address,
                    range,
                    key,
                )?;
            }
        }
        Ok(changed)
    }

    fn rewrite_change(
        &mut self,
        owner: u64,
        vcpu: u8,
        raw: u64,
        start: u64,
        length: u64,
        begin: bool,
    ) -> Result<(), i64> {
        let handle = self.authorize(owner, raw)?;
        if !user_range_valid(start, length) {
            return Err(EINVAL);
        }
        let range = RewriteRange {
            start,
            end: start + length,
        };
        let slot = usize::from(handle.slot);
        let root = self.spaces.root(handle).map_err(|_| ESTALE)?;
        let key = if begin {
            if self.rewrite[slot].is_some() {
                return Err(EBUSY);
            }
            Self::rekey_tree(root, PGD_SHIFT, 0, range, None)?;
            self.rewrite[slot] = Some(range);
            GFLUX_KERNEL_PKEY
        } else {
            if self.rewrite[slot] != Some(range) {
                return Err(EINVAL);
            }
            self.rewrite[slot] = None;
            GFLUX_DATA_PKEY
        };
        // No allocation or fallible external input remains after admission.
        if Self::rekey_tree(root, PGD_SHIFT, 0, range, Some(key)).expect("R0-owned rewrite tree") {
            self.changed(handle, vcpu);
        }
        Ok(())
    }

    fn clear_tree(table: u64, shift: u32, prefix: u64, start: u64, end: u64) -> bool {
        let mut changed = false;
        for index in 0..ENTRIES {
            let address = prefix | ((index as u64) << shift);
            if address >= end
                || address + (1_u64 << shift) <= start
                || Self::borrowed(shift, prefix, index)
            {
                continue;
            }
            let entry = unsafe { read_entry(table, index) };
            if entry & HW_PRESENT == 0 {
                continue;
            }
            if shift == PAGE_SHIFT {
                unsafe { write_entry(table, index, 0) };
                changed = true;
            } else {
                assert!(entry & HW_HUGE == 0);
                changed |= Self::clear_tree(
                    entry & HW_ADDRESS_MASK,
                    shift - INDEX_BITS,
                    address,
                    start,
                    end,
                );
            }
        }
        changed
    }

    fn invalidate(
        &mut self,
        owner: u64,
        vcpu: u8,
        raw: u64,
        start: u64,
        end: u64,
    ) -> Result<(), i64> {
        let handle = self.authorize(owner, raw)?;
        if start >= end
            || end > USER_END
            || !start.is_multiple_of(PAGE_SIZE)
            || !end.is_multiple_of(PAGE_SIZE)
        {
            return Err(EINVAL);
        }
        let root = self.spaces.root(handle).map_err(|_| ESTALE)?;
        if Self::clear_tree(root, PGD_SHIFT, 0, start, end) {
            self.changed(handle, vcpu);
        }
        Ok(())
    }
}

unsafe fn read_entry(table: u64, index: usize) -> u64 {
    unsafe { read_volatile(physical_pointer::<u64>(table).add(index)) }
}
unsafe fn write_entry(table: u64, index: usize, entry: u64) {
    unsafe { write_volatile(physical_pointer::<u64>(table).add(index), entry) };
}

struct LockedState {
    locked: AtomicBool,
    state: UnsafeCell<State>,
}
// All access is under the short service lock. Interrupts are masked; waiters
// handle private TLB mailboxes without acquiring this lock or entering r3.
unsafe impl Sync for LockedState {}
static STATE: LockedState = LockedState {
    locked: AtomicBool::new(false),
    state: UnsafeCell::new(State::new()),
};
struct Guard;
impl Guard {
    fn lock() -> Self {
        while STATE
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            super::smp::poll_tlb_request();
            core::hint::spin_loop();
        }
        Self
    }
}
impl Deref for Guard {
    type Target = State;
    fn deref(&self) -> &State {
        unsafe { &*STATE.state.get() }
    }
}
impl DerefMut for Guard {
    fn deref_mut(&mut self) -> &mut State {
        unsafe { &mut *STATE.state.get() }
    }
}
impl Drop for Guard {
    fn drop(&mut self) {
        STATE.locked.store(false, Ordering::Release);
    }
}

pub fn create(owner: u64, software_root: u64) -> i64 {
    Guard::lock()
        .create(owner, software_root)
        .map_or_else(|error| error, |handle| handle as i64)
}
pub fn switch(owner: u64, vcpu: u8, handle: u64) -> i64 {
    Guard::lock()
        .switch(owner, vcpu, handle)
        .map_or_else(|error| error, |()| 0)
}
pub fn destroy(owner: u64, handle: u64) -> i64 {
    Guard::lock()
        .destroy(owner, handle)
        .map_or_else(|error| error, |()| 0)
}
pub fn sync(owner: u64, vcpu: u8, handle: u64, address: u64, pages: u64) -> i64 {
    Guard::lock()
        .sync(owner, vcpu, handle, address, pages)
        .map_or_else(|error| error, |()| 0)
}
pub fn invalidate(owner: u64, vcpu: u8, handle: u64, start: u64, end: u64) -> i64 {
    Guard::lock()
        .invalidate(owner, vcpu, handle, start, end)
        .map_or_else(|error| error, |()| 0)
}
pub fn rewrite_change(
    owner: u64,
    vcpu: u8,
    handle: u64,
    start: u64,
    length: u64,
    begin: bool,
) -> i64 {
    Guard::lock()
        .rewrite_change(owner, vcpu, handle, start, length, begin)
        .map_or_else(|error| error, |()| 0)
}
pub fn reserve(owner: u64, handle: u64, address: u64, length: u64) -> i64 {
    let state = Guard::lock();
    if let Err(error) = state.authorize(owner, handle) {
        return error;
    }
    if user_range_valid(address, length) {
        0
    } else {
        EINVAL
    }
}

/// Exercise the same constructor, PTE decoder, allocator and CR3 path used by
/// Linux. This runs before its buddy allocator owns the zeroed instance pool;
/// the temporary source pages are cleared again before handing it to Linux.
pub fn self_test(vcpu: u8) {
    const OWNER: u64 = 1;
    const OTHER_OWNER: u64 = 2;
    const TEST_PAGES: u64 = 10;
    const ADDRESS: u64 = IDENTITY_END;
    const HIGH_ADDRESS: u64 = 0x3000_0000_0000 + PMD_SIZE;
    const RUNTIME_ADDRESS: u64 = 0x100000;
    let mut state = Guard::lock();
    let mut handles = [0; 2];
    for (index, handle) in handles.iter_mut().enumerate() {
        let software = MEMORY.start + index as u64 * 5 * PAGE_SIZE;
        let frame = software + 4 * PAGE_SIZE;
        let table_flags = SW_PRESENT | SW_READ | SW_WRITE | SW_ACCESSED | SW_DIRTY;
        unsafe {
            write_entry(software, 0, (software + PAGE_SIZE) | table_flags);
            write_entry(
                software,
                (HIGH_ADDRESS >> PGD_SHIFT) as usize,
                (software + PAGE_SIZE) | table_flags,
            );
            write_entry(
                software + PAGE_SIZE,
                0,
                (software + 2 * PAGE_SIZE) | table_flags,
            );
            write_entry(
                software + PAGE_SIZE,
                1,
                (software + 2 * PAGE_SIZE) | table_flags,
            );
            write_entry(
                software + 2 * PAGE_SIZE,
                0,
                (software + 3 * PAGE_SIZE) | table_flags,
            );
            write_entry(
                software + 2 * PAGE_SIZE,
                1,
                (software + 3 * PAGE_SIZE) | table_flags,
            );
            write_entry(software + 3 * PAGE_SIZE, 0, frame | table_flags);
            write_entry(
                software + 3 * PAGE_SIZE,
                (RUNTIME_ADDRESS >> PAGE_SHIFT) as usize,
                frame | table_flags,
            );
            write_volatile(physical_pointer::<u64>(frame), index as u64 + 100);
        }
        *handle = state.create(OWNER, software).expect("construct mm");
        let root = state
            .spaces
            .root(state.authorize(OWNER, *handle).unwrap())
            .unwrap();
        unsafe {
            let pdpt = read_entry(root, 0) & HW_ADDRESS_MASK;
            let pd = read_entry(pdpt, 0) & HW_ADDRESS_MASK;
            for address in (gflux_r0::layout::PROBE_START..gflux_r0::layout::PROBE_END)
                .step_by(PMD_SIZE as usize)
            {
                assert_eq!(
                    read_entry(pd, (address >> PMD_SHIFT) as usize),
                    0,
                    "Linux root retained a boot-probe alias"
                );
            }
        }
        assert_eq!(state.authorize(OTHER_OWNER, *handle), Err(EPERM));
        state
            .sync(OWNER, vcpu, *handle, ADDRESS, 1)
            .expect("project Linux PTE");
        state
            .sync(OWNER, vcpu, *handle, HIGH_ADDRESS, 1)
            .expect("project high Linux PTE");
        state
            .sync(OWNER, vcpu, *handle, 0, 1)
            .expect("project zero-page PTE");
        state
            .sync(OWNER, vcpu, *handle, RUNTIME_ADDRESS, 1)
            .expect("project runtime-header PTE");
        assert_eq!(
            state
                .spaces
                .tlb_generation(state.authorize(OWNER, *handle).unwrap()),
            Ok(1)
        );
    }
    assert_eq!(
        unsafe {
            read_entry(
                super::image::kernel_root(),
                (HIGH_ADDRESS >> PGD_SHIFT) as usize,
            )
        },
        0
    );
    let mut values = [100_u64, 101];
    let boot_header = unsafe { read_volatile(physical_pointer::<u64>(RUNTIME_ADDRESS)) };
    for index in [0, 1, 0] {
        state
            .switch(OWNER, vcpu, handles[index])
            .expect("switch real CR3");
        assert_eq!(
            unsafe { read_volatile(ADDRESS as *const u64) },
            values[index]
        );
        values[index] += 1;
        unsafe { write_volatile(ADDRESS as *mut u64, values[index]) };
        assert_eq!(
            unsafe { read_volatile(HIGH_ADDRESS as *const u64) },
            values[index]
        );
        assert_eq!(
            unsafe { read_volatile(RUNTIME_ADDRESS as *const u64) },
            values[index]
        );
        // Address zero is a legal hardware mapping, but never a Rust pointer.
        let zero_value: u64;
        unsafe {
            core::arch::asm!("mov {}, [{}]", out(reg) zero_value, in(reg) 0_u64,
            options(nostack, preserves_flags, readonly))
        };
        assert_eq!(zero_value, values[index]);
        assert_eq!(
            unsafe { read_volatile(physical_pointer::<u64>(RUNTIME_ADDRESS)) },
            boot_header
        );
    }
    // A rejected two-page update must not publish its first otherwise-valid
    // substitution. The second candidate tries to expose an r0 table frame.
    let first_pte = MEMORY.start + 3 * PAGE_SIZE;
    let saved = unsafe { read_volatile(physical_pointer::<u64>(first_pte)) };
    unsafe {
        write_volatile(
            physical_pointer::<u64>(first_pte),
            (MEMORY.start + 9 * PAGE_SIZE) | (saved & !PAGE_MASK),
        );
        write_volatile(
            physical_pointer::<u64>(first_pte).add(1),
            TABLE_START | SW_PRESENT | SW_READ,
        );
    }
    assert_eq!(state.sync(OWNER, vcpu, handles[0], ADDRESS, 2), Err(EPERM));
    assert_eq!(unsafe { read_volatile(ADDRESS as *const u64) }, values[0]);
    unsafe {
        write_volatile(physical_pointer::<u64>(first_pte), saved);
        write_volatile(physical_pointer::<u64>(first_pte).add(1), 0);
    }
    state
        .sync(OWNER, vcpu, handles[0], ADDRESS, 1)
        .expect("identical retry preserves A/D");
    assert_eq!(
        state
            .spaces
            .tlb_generation(state.authorize(OWNER, handles[0]).unwrap()),
        Ok(1)
    );
    assert_eq!(state.destroy(OWNER, handles[0]), Err(EBUSY));
    state
        .invalidate(OWNER, vcpu, handles[0], ADDRESS, ADDRESS + PAGE_SIZE)
        .expect("revoke active mapping");
    let first = state.authorize(OWNER, handles[0]).unwrap();
    let root = state.spaces.root(first).unwrap();
    let slot = state.leaf_slot(root, ADDRESS, false).unwrap().unwrap();
    assert_eq!(unsafe { read_volatile(slot) }, 0);
    assert_eq!(state.spaces.tlb_generation(first), Ok(2));
    // Failed admission cannot rekey a valid prefix before discovering RX.
    unsafe {
        write_volatile(
            physical_pointer::<u64>(first_pte).add(1),
            (MEMORY.start + 9 * PAGE_SIZE) | SW_PRESENT | SW_READ | SW_EXEC,
        );
    }
    state.sync(OWNER, vcpu, handles[0], ADDRESS, 2).unwrap();
    assert_eq!(
        state.rewrite_change(OTHER_OWNER, vcpu, handles[0], ADDRESS, 2 * PAGE_SIZE, true),
        Err(EPERM)
    );
    assert_eq!(
        state.rewrite_change(OWNER, vcpu, handles[0], ADDRESS, 2 * PAGE_SIZE, true),
        Err(EPERM)
    );
    assert!(state.rewrite[usize::from(first.slot)].is_none());
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(slot) }),
        GFLUX_DATA_PKEY
    );
    unsafe { write_volatile(physical_pointer::<u64>(first_pte).add(1), 0) };
    state
        .invalidate(
            OWNER,
            vcpu,
            handles[0],
            ADDRESS + PAGE_SIZE,
            ADDRESS + 2 * PAGE_SIZE,
        )
        .unwrap();
    state
        .rewrite_change(OWNER, vcpu, handles[0], ADDRESS, 2 * PAGE_SIZE, true)
        .unwrap();
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(slot) }),
        GFLUX_KERNEL_PKEY
    );
    assert_eq!(
        state.rewrite_change(OWNER, vcpu, handles[0], ADDRESS, PAGE_SIZE, true),
        Err(EBUSY)
    );
    assert_eq!(
        state.rewrite_change(OWNER, vcpu, handles[0], ADDRESS, PAGE_SIZE, false),
        Err(EINVAL)
    );
    // Revoke/repair and a newly populated page both inherit the active key.
    state
        .invalidate(OWNER, vcpu, handles[0], ADDRESS, ADDRESS + PAGE_SIZE)
        .unwrap();
    unsafe {
        write_volatile(
            physical_pointer::<u64>(first_pte).add(1),
            (MEMORY.start + 9 * PAGE_SIZE) | (saved & !PAGE_MASK),
        );
    }
    state.sync(OWNER, vcpu, handles[0], ADDRESS, 2).unwrap();
    let second_slot = state
        .leaf_slot(root, ADDRESS + PAGE_SIZE, false)
        .unwrap()
        .unwrap();
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(slot) }),
        GFLUX_KERNEL_PKEY
    );
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(second_slot) }),
        GFLUX_KERNEL_PKEY
    );
    // Linux publishes final RX while the data key remains closed.
    unsafe {
        write_volatile(
            physical_pointer::<u64>(first_pte),
            (saved & !SW_WRITE) | SW_EXEC,
        );
    }
    state.sync(OWNER, vcpu, handles[0], ADDRESS, 1).unwrap();
    assert_eq!(unsafe { read_volatile(slot) } & (HW_WRITE | HW_NX), 0);
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(slot) }),
        GFLUX_KERNEL_PKEY
    );
    state
        .rewrite_change(OWNER, vcpu, handles[0], ADDRESS, 2 * PAGE_SIZE, false)
        .unwrap();
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(slot) }),
        GFLUX_DATA_PKEY
    );
    assert_eq!(unsafe { read_volatile(slot) } & (HW_WRITE | HW_NX), 0);
    assert_eq!(
        gflux_r0::mpk::pte_key(unsafe { read_volatile(second_slot) }),
        GFLUX_DATA_PKEY
    );
    // Inactive-mm teardown must also retire a transaction before slot reuse.
    state
        .rewrite_change(OWNER, vcpu, handles[1], ADDRESS, PAGE_SIZE, true)
        .unwrap();
    state
        .switch(OWNER, vcpu, 0)
        .expect("restore kernel template");
    for handle in handles {
        state.destroy(OWNER, handle).expect("destroy inactive mm");
        assert_eq!(state.authorize(OWNER, handle), Err(ESTALE));
    }
    assert!(state.allocated.iter().all(|word| *word == 0));
    assert!(state.rewrite.iter().all(Option::is_none));
    unsafe {
        write_bytes(
            physical_pointer::<u8>(MEMORY.start),
            0,
            (TEST_PAGES * PAGE_SIZE) as usize,
        )
    };
    crate::println!(
        "[gflux-r0] Linux mm isolation passed: distinct_roots=true shared_pte_decode=true frames_reclaimed=true low_runtime_isolated=true boot_probe_absent=true"
    );
    crate::println!(
        "[gflux-r0] rewrite projection test passed: reject_rx_atomic=1 repair_key=1 final_rx=1 teardown=1"
    );
}
