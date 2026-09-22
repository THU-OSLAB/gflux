//! Load a GRUB-supplied Linux executable into its reserved guest arena.
//! This runs after bring-up probes, whose delegated-fault virtual window is
//! reused to read the Multiboot module. Linux entry is a separate boot phase.

use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering, compiler_fence};
use gflux_r0::abi::LinuxBootInfo;
use gflux_r0::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};
use gflux_r0::layout::{
    LINUX_SHARED_END, LINUX_SHARED_START, R3_DIRECT_BASE, kernel_physical, physical_pointer,
};
use gflux_r0::linux_mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};

const PAGE_SIZE: u64 = 4096;
const HUGE_SIZE: u64 = 2 * 1024 * 1024;
const MODULE_MIN: u64 = 6 * 1024 * 1024;
const TABLE_START: u64 = 40 * 1024 * 1024;
const TABLE_END: u64 = 42 * 1024 * 1024;
const PRESENT: u64 = 1;
const WRITABLE: u64 = 1 << 1;
const USER: u64 = 1 << 2;
const CACHE_DISABLE: u64 = 1 << 4;
const ACCESSED: u64 = 1 << 5;
const DIRTY: u64 = 1 << 6;
const HUGE: u64 = 1 << 7;
const NX: u64 = 1 << 63;
const ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
const MULTIBOOT_MEMORY: u32 = 1 << 0;
const MULTIBOOT_MODULES: u32 = 1 << 3;
const POOL_START: u64 = 128 * 1024 * 1024;
const POOL_END: u64 = 192 * 1024 * 1024;
const _: () = assert!(R3_DIRECT_BASE + POOL_END == LINUX_SHARED_END);
static NEXT_TABLE: AtomicU64 = AtomicU64::new(0);
static LOW_MEMORY_END: AtomicU64 = AtomicU64::new(0);
static TSC_HZ: AtomicU64 = AtomicU64::new(0);
static MAPPING_LOCK: AtomicBool = AtomicBool::new(false);

#[repr(C, align(4096))]
struct BootPage(LinuxBootInfo);
#[unsafe(link_section = ".user_bss")]
static mut BOOT_PAGE: BootPage = BootPage(LinuxBootInfo::new());

#[repr(C)]
#[derive(Clone, Copy)]
struct MultibootPrefix {
    flags: u32,
    mem_lower: u32,
    mem_upper: u32,
    boot_device: u32,
    command_line: u32,
    module_count: u32,
    modules: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Module {
    start: u32,
    end: u32,
    command_line: u32,
    reserved: u32,
}

unsafe extern "C" {
    static mut pd_table: u64;
    static mut pml4_table: u64;
}

/// All APs have left the low trampoline and installed high-half GDTs. Removing
/// this alias makes accidental physical-as-virtual r0 accesses fail visibly,
/// and frees the zero-page/runtime-header window for future process mappings.
pub fn retire_boot_identity() {
    let (text_flags, text_physical) =
        user_translation(gflux_r0::layout::PROBE_START).expect("probe text missing");
    let (data_flags, data_physical) =
        user_translation(gflux_r0::layout::PROBE_START + HUGE_SIZE).expect("probe data missing");
    assert_eq!(text_physical, gflux_r0::layout::PROBE_PHYSICAL_START);
    assert_eq!(
        data_physical,
        gflux_r0::layout::PROBE_PHYSICAL_START + HUGE_SIZE
    );
    assert_eq!(text_flags & (WRITABLE | NX), 0);
    assert_eq!(data_flags & (WRITABLE | NX), WRITABLE | NX);
    let mut gdt = super::DescriptorTablePointer { limit: 0, base: 0 };
    let mut idt = super::DescriptorTablePointer { limit: 0, base: 0 };
    unsafe {
        core::arch::asm!("sgdt [{}]", "sidt [{}]", in(reg) &mut gdt, in(reg) &mut idt,
            options(nostack, preserves_flags));
    }
    assert!(gdt.base >= gflux_r0::layout::KERNEL_BASE && idt.base >= gflux_r0::layout::KERNEL_BASE);
    verify_supervisor_mapping(gflux_r0::layout::KERNEL_BASE, false, false);
    verify_supervisor_mapping(gflux_r0::layout::DIRECT_BASE, true, false);
    verify_supervisor_mapping(
        gflux_r0::layout::DIRECT_BASE + gflux_r0::linux_mm::MMIO_START,
        true,
        true,
    );
    unsafe { write_volatile(core::ptr::addr_of_mut!(pd_table), 0) };
    super::smp::synchronize_loader_mappings();
    let ip: u64;
    let sp: u64;
    unsafe {
        core::arch::asm!(
            "lea {}, [rip + 2f]", "2:", "mov {}, rsp",
            out(reg) ip, out(reg) sp, options(nomem, nostack, preserves_flags),
        );
    }
    assert!(ip >= gflux_r0::layout::KERNEL_BASE && sp >= gflux_r0::layout::KERNEL_BASE);
    assert_eq!(unsafe { read_volatile(core::ptr::addr_of!(pd_table)) }, 0);
    assert_eq!(super::tlb::current_root(), kernel_root());
    crate::println!(
        "[gflux-r0] high-half ready: ip={:#x} sp={:#x} cr3={:#x} low_boot_unmapped=true",
        ip,
        sp,
        kernel_root(),
    );
}

fn verify_supervisor_mapping(address: u64, nx: bool, uncached: bool) {
    let mut table = kernel_root();
    for shift in [39, 30, 21] {
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        assert!(entry & PRESENT != 0 && entry & USER == 0);
        if shift == 21 {
            assert!(entry & HUGE != 0);
            assert_eq!(entry & NX != 0, nx);
            assert_eq!(entry & CACHE_DISABLE != 0, uncached);
        }
        table = entry & ADDRESS_MASK;
    }
}

struct IdentityMapper {
    next_table: u64,
}

impl IdentityMapper {
    // Construct the distinct R3 mapping without creating a low identity alias
    // of its image/RAM. Only the pre-Linux boot probes use map_page_to below.
    unsafe fn map_r3_range(&mut self, start: u64, end: u64, flags: u64) {
        let mut physical = start;
        while physical < end {
            let address = R3_DIRECT_BASE + physical;
            let mut table = kernel_root();
            for shift in [39, 30, 21] {
                let slot = unsafe {
                    physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize)
                };
                let mut entry = unsafe { read_volatile(slot) };
                if entry & PRESENT == 0 {
                    assert!(self.next_table + PAGE_SIZE <= TABLE_END);
                    let next = self.next_table;
                    self.next_table += PAGE_SIZE;
                    unsafe { write_bytes(physical_pointer::<u8>(next), 0, PAGE_SIZE as usize) };
                    entry = next | PRESENT | WRITABLE | USER;
                    unsafe { write_volatile(slot, entry) };
                }
                assert_eq!(entry & (PRESENT | USER | HUGE), PRESENT | USER);
                table = entry & ADDRESS_MASK;
            }
            unsafe {
                write_volatile(
                    physical_pointer::<u64>(table).add(((address >> 12) & 511) as usize),
                    physical | flags,
                )
            };
            physical += PAGE_SIZE;
        }
    }

    unsafe fn map_page(&mut self, address: u64, flags: u64) {
        unsafe { self.map_page_to(address, address, flags) };
    }

    unsafe fn map_page_to(&mut self, address: u64, physical: u64, flags: u64) {
        assert!(address < 1024 * 1024 * 1024 && address.is_multiple_of(PAGE_SIZE));
        assert!(physical.is_multiple_of(PAGE_SIZE));
        let directory =
            unsafe { core::ptr::addr_of_mut!(pd_table).add((address / HUGE_SIZE) as usize) };
        let old = unsafe { read_volatile(directory) };
        let table = if old & PRESENT != 0 && old & HUGE == 0 {
            old & ADDRESS_MASK
        } else {
            assert!(
                self.next_table + PAGE_SIZE <= TABLE_END,
                "Linux loader page-table arena exhausted"
            );
            let table = self.next_table;
            self.next_table += PAGE_SIZE;
            let base = old & ADDRESS_MASK & !(HUGE_SIZE - 1);
            for index in 0..512 {
                let entry = if old & PRESENT != 0 {
                    (base + index * PAGE_SIZE) | (old & (PRESENT | WRITABLE | USER | NX))
                } else {
                    0
                };
                unsafe {
                    write_volatile(physical_pointer::<u64>(table).add(index as usize), entry)
                };
            }
            unsafe { write_volatile(directory, table | PRESENT | WRITABLE | USER) };
            table
        };
        let slot = ((address % HUGE_SIZE) / PAGE_SIZE) as usize;
        unsafe { write_volatile(physical_pointer::<u64>(table).add(slot), physical | flags) };
        assert_eq!(
            unsafe { read_volatile(physical_pointer::<u64>(table).add(slot)) },
            physical | flags
        );
    }

    unsafe fn map_range(&mut self, start: u64, end: u64, flags: u64) {
        let mut page = start & !(PAGE_SIZE - 1);
        while page < end {
            unsafe { self.map_page(page, flags) };
            page += PAGE_SIZE;
        }
    }
}

/// Multiboot metadata itself is bootloader-owned and lives below the kernel.
/// Every module and ELF destination is bounded before being dereferenced.
pub unsafe fn load_multiboot_module(info_address: u32) -> Option<u64> {
    assert!((info_address as usize) < 0x100000 - size_of::<MultibootPrefix>());
    let info =
        unsafe { read_unaligned(physical_pointer::<MultibootPrefix>(u64::from(info_address))) };
    if info.flags & MULTIBOOT_MODULES == 0 || info.module_count == 0 {
        return None;
    }
    assert_eq!(info.module_count, 1, "expected one gflux-r3 ELF module");
    assert!(info.flags & MULTIBOOT_MEMORY != 0);
    let memory_end = (u64::from(info.mem_upper) + 1024) * 1024;
    LOW_MEMORY_END.store(memory_end, Ordering::Release);
    assert!(
        memory_end >= LINUX_IMAGE_END,
        "insufficient low RAM for Linux image arena"
    );
    assert!((info.modules as usize) < 0x100000 - size_of::<Module>());
    let module = unsafe { read_unaligned(physical_pointer::<Module>(u64::from(info.modules))) };
    let start = u64::from(module.start);
    let end = u64::from(module.end);
    assert!(
        start >= MODULE_MIN && end > start && end <= TABLE_START,
        "Linux module overlaps reserved memory"
    );

    let mut mapper = IdentityMapper {
        next_table: TABLE_START,
    };
    // Revoke the entire probe alias window, not just the module's portion:
    // those aliases can otherwise still write the physical Linux image arena.
    // Every AP must acknowledge the revocation before destination bytes change.
    unsafe { mapper.map_range(MODULE_MIN, TABLE_START, PRESENT | NX) };
    super::smp::synchronize_loader_mappings();
    let source = unsafe {
        core::slice::from_raw_parts(physical_pointer::<u8>(start), (end - start) as usize)
    };
    let image = ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END)
        .expect("invalid Linux guest ELF");
    let mut segments = 0;
    for segment in image.segments() {
        let destination = physical_pointer::<u8>(segment.physical_address);
        let data = image.segment_bytes(&segment);
        unsafe {
            let footprint = (segment.memory_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
            write_bytes(destination, 0, footprint as usize);
            copy_nonoverlapping(data.as_ptr(), destination, data.len());
        }
        let flags = PRESENT
            | USER
            | if segment.flags & PF_WRITE != 0 {
                WRITABLE
            } else {
                0
            }
            | if segment.flags & PF_EXECUTE == 0 {
                NX
            } else {
                0
            };
        unsafe {
            mapper.map_r3_range(
                segment.physical_address,
                segment.physical_address + segment.memory_size,
                flags,
            )
        };
        let copied = unsafe { core::slice::from_raw_parts(destination, data.len()) };
        assert_eq!(copied, data, "Linux load copy verification failed");
        let bss = unsafe {
            core::slice::from_raw_parts(
                destination.add(data.len()),
                segment.memory_size as usize - data.len(),
            )
        };
        assert!(
            bss.iter().all(|byte| *byte == 0),
            "Linux BSS was not zeroed"
        );
        segments += 1;
    }
    super::smp::synchronize_loader_mappings();
    assert_eq!(
        unsafe { read_volatile(core::ptr::addr_of!(pd_table)) } & USER,
        0
    );
    crate::println!(
        "[gflux-r0] Linux ELF loaded: entry={:#x} segments={} copy_and_bss_verified=true",
        image.entry(),
        segments
    );
    NEXT_TABLE.store(mapper.next_table, Ordering::Release);
    Some(image.entry())
}

pub unsafe fn prepare_runtime() -> u64 {
    assert!(LOW_MEMORY_END.load(Ordering::Acquire) >= POOL_END);
    let mut mapper = IdentityMapper {
        next_table: NEXT_TABLE.load(Ordering::Acquire),
    };
    assert!(mapper.next_table >= TABLE_START);
    unsafe {
        write_bytes(
            physical_pointer::<u8>(POOL_START),
            0,
            (POOL_END - POOL_START) as usize,
        );
        mapper.map_r3_range(POOL_START, POOL_END, PRESENT | WRITABLE | USER | NX);
        // Every process root borrows these PDPTs. Allocate the top-level
        // vmalloc entries before cloning any root so later kernel mappings
        // become visible everywhere without changing per-process PML4 pages.
        for index in (VMALLOC_START >> PGD_SHIFT)..(VMALLOC_END >> PGD_SHIFT) {
            let slot = core::ptr::addr_of_mut!(pml4_table).add(index as usize);
            if read_volatile(slot) & PRESENT == 0 {
                assert!(mapper.next_table + PAGE_SIZE <= TABLE_END);
                write_bytes(
                    physical_pointer::<u8>(mapper.next_table),
                    0,
                    PAGE_SIZE as usize,
                );
                write_volatile(slot, mapper.next_table | PRESENT | WRITABLE | USER);
                mapper.next_table += PAGE_SIZE;
            }
        }
    }
    let info = LinuxBootInfo {
        tsc_hz: super::guest_cpu::tsc_hz(),
        ..LinuxBootInfo::new()
    };
    assert!(info.tsc_hz != 0, "TSC calibration failed");
    TSC_HZ.store(info.tsc_hz, Ordering::Release);
    super::sidecar::enable_linux_timers(info.tsc_hz);
    let pointer = unsafe { core::ptr::addr_of_mut!(BOOT_PAGE.0) };
    unsafe {
        pointer.write(info);
        mapper.map_page_to(
            pointer as u64,
            gflux_r0::layout::probe_physical(pointer as u64),
            PRESENT | USER | NX,
        );
    }
    NEXT_TABLE.store(mapper.next_table, Ordering::Release);
    super::smp::synchronize_loader_mappings();
    pointer as u64
}

pub fn runtime_tsc_hz() -> u64 {
    TSC_HZ.load(Ordering::Acquire)
}

pub fn kernel_root() -> u64 {
    kernel_physical(core::ptr::addr_of!(pml4_table) as u64)
}

/// The image and leased memory pool use the biased R3 direct map. Validate
/// every leaf, not merely the arena bounds, before r0 touches a CPL3 buffer.
pub fn user_range(address: u64, length: u64, writable: bool, executable: bool) -> bool {
    let Some(end) = address.checked_add(length) else {
        return false;
    };
    if length == 0
        || !((address >= LINUX_SHARED_START && end <= LINUX_SHARED_END)
            || (address >= VMALLOC_START && end <= VMALLOC_END))
    {
        return false;
    }
    let mut page = address & !(PAGE_SIZE - 1);
    while page < end {
        let Some(leaf) = user_leaf(page) else {
            return false;
        };
        if leaf & (PRESENT | USER) != PRESENT | USER
            || (writable && leaf & WRITABLE == 0)
            || (executable && leaf & NX != 0)
        {
            return false;
        }
        page += PAGE_SIZE;
    }
    true
}

fn user_leaf(address: u64) -> Option<u64> {
    user_translation(address).map(|(flags, _)| flags)
}

fn user_translation(address: u64) -> Option<(u64, u64)> {
    let mut table = kernel_root();
    let mut writable = true;
    let mut nx = false;
    for shift in [39, 30, 21, 12] {
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        if entry & (PRESENT | USER) != PRESENT | USER {
            return None;
        }
        writable &= entry & WRITABLE != 0;
        nx |= entry & NX != 0;
        if shift == 12 || (shift != 39 && entry & HUGE != 0) {
            let offset_mask = (1_u64 << shift) - 1;
            return Some((
                (entry & !(WRITABLE | NX))
                    | if writable { WRITABLE } else { 0 }
                    | if nx { NX } else { 0 },
                (entry & ADDRESS_MASK & !offset_mask) | (address & offset_mask),
            ));
        }
        table = entry & ADDRESS_MASK;
    }
    None
}

fn kernel_buffer_range(address: u64, length: usize) -> bool {
    address.checked_add(length as u64).is_some_and(|end| {
        (address >= LINUX_SHARED_START && end <= LINUX_SHARED_END)
            || (address >= VMALLOC_START && end <= VMALLOC_END)
    })
}

/// Snapshot through owned physical backing, not a checked-then-dereferenced
/// vmalloc VA which another guest CPU could unmap while this gate has IF=0.
/// Kernel page-table frames are retained, and this instance's image/RAM cannot
/// be reassigned while its workers are live. Mixed concurrent input is still
/// untrusted and must be validated by the consuming service.
pub fn copy_from_kernel_buffer(address: u64, output: &mut [u8]) -> bool {
    if !kernel_buffer_range(address, output.len()) {
        return false;
    }
    let mut done = 0;
    while done < output.len() {
        let current = address + done as u64;
        let Some((_, physical)) = user_translation(current) else {
            return false;
        };
        let count = (output.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if physical < LINUX_IMAGE_START
            || physical
                .checked_add(count as u64)
                .is_none_or(|end| end > POOL_END)
        {
            return false;
        }
        for index in 0..count {
            output[done + index] =
                unsafe { read_volatile(physical_pointer::<u8>(physical + index as u64)) };
        }
        done += count;
    }
    true
}

pub fn copy_to_kernel_buffer(address: u64, input: &[u8]) -> bool {
    if !kernel_buffer_range(address, input.len()) {
        return false;
    }
    let mut done = 0;
    while done < input.len() {
        let current = address + done as u64;
        let Some((flags, physical)) = user_translation(current) else {
            return false;
        };
        let count = (input.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if flags & WRITABLE == 0
            || physical < LINUX_IMAGE_START
            || physical
                .checked_add(count as u64)
                .is_none_or(|end| end > POOL_END)
        {
            return false;
        }
        for index in 0..count {
            unsafe {
                write_volatile(
                    physical_pointer::<u8>(physical + index as u64),
                    input[done + index],
                )
            };
        }
        done += count;
    }
    true
}

/// Initial kernel-vmalloc service: only fresh mappings (or identical retries)
/// of this instance's RAM are accepted. Partial batches remain installed on
/// error. Unmap completes a shootdown before the single Linux CPU can reuse
/// backing pages; multi-CPU mappings need the address-space generation protocol.
pub fn map_kernel_pages(address: u64, physical: u64, pages: u64, prot: u64) -> i64 {
    const PROT_READ: u64 = 1;
    const PROT_WRITE: u64 = 2;
    const PROT_EXEC: u64 = 4;
    if pages == 0
        || pages > 512
        || !address.is_multiple_of(PAGE_SIZE)
        || !physical.is_multiple_of(PAGE_SIZE)
        || prot & PROT_READ == 0
        || prot & !7 != 0
        || prot & (PROT_WRITE | PROT_EXEC) == PROT_WRITE | PROT_EXEC
    {
        return -22;
    }
    let length = pages * PAGE_SIZE;
    if address < VMALLOC_START
        || address
            .checked_add(length)
            .is_none_or(|end| end > VMALLOC_END)
        || physical < POOL_START
        || physical
            .checked_add(length)
            .is_none_or(|end| end > POOL_END)
    {
        return -1;
    }
    while MAPPING_LOCK
        .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
        .is_err()
    {
        super::smp::poll_tlb_request();
        core::hint::spin_loop();
    }
    let flags = PRESENT
        | USER
        | if prot & PROT_WRITE != 0 { WRITABLE } else { 0 }
        | if prot & PROT_EXEC == 0 { NX } else { 0 };
    let mut result = 0;
    let mut next = NEXT_TABLE.load(Ordering::Relaxed);
    // At most two paths of three new tables for a <=2 MiB batch.
    if next + 6 * PAGE_SIZE > TABLE_END {
        result = -12;
    }
    for index in 0..pages {
        if result != 0 {
            break;
        }
        let va = address + index * PAGE_SIZE;
        let pa = physical + index * PAGE_SIZE;
        let expected = pa | flags;
        if let Some(old) = user_leaf(va) {
            if old & !(ACCESSED | DIRTY) != expected {
                result = -17;
                break;
            }
            continue;
        }
        let mut table = kernel_root();
        for shift in [39, 30, 21] {
            let slot =
                unsafe { physical_pointer::<u64>(table).add(((va >> shift) & 511) as usize) };
            let mut entry = unsafe { read_volatile(slot) };
            if entry & PRESENT == 0 {
                unsafe { write_bytes(physical_pointer::<u8>(next), 0, PAGE_SIZE as usize) };
                compiler_fence(Ordering::Release);
                entry = next | PRESENT | WRITABLE | USER;
                unsafe { write_volatile(slot, entry) };
                next += PAGE_SIZE;
            }
            if entry & (PRESENT | USER | WRITABLE) != PRESENT | USER | WRITABLE || entry & HUGE != 0
            {
                result = -1;
                break;
            }
            table = entry & ADDRESS_MASK;
        }
        if result != 0 {
            break;
        }
        unsafe {
            let old =
                read_volatile(physical_pointer::<u64>(table).add(((va >> 12) & 511) as usize));
            if old & PRESENT != 0 && old & !(ACCESSED | DIRTY) != expected {
                result = -17;
                break;
            }
            write_volatile(
                physical_pointer::<u64>(table).add(((va >> 12) & 511) as usize),
                expected,
            );
            core::arch::asm!("invlpg [{}]", in(reg) va, options(nostack, preserves_flags));
        }
    }
    NEXT_TABLE.store(next, Ordering::Release);
    MAPPING_LOCK.store(false, Ordering::Release);
    result
}

pub fn unmap_kernel_pages(address: u64, pages: u64) -> i64 {
    if pages == 0
        || pages > 512
        || !address.is_multiple_of(PAGE_SIZE)
        || address < VMALLOC_START
        || address
            .checked_add(pages * PAGE_SIZE)
            .is_none_or(|end| end > VMALLOC_END)
    {
        return -22;
    }
    while MAPPING_LOCK
        .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
        .is_err()
    {
        super::smp::poll_tlb_request();
        core::hint::spin_loop();
    }
    for index in 0..pages {
        let va = address + index * PAGE_SIZE;
        let mut table = kernel_root();
        let mut exists = true;
        for shift in [39, 30, 21] {
            let entry = unsafe {
                read_volatile(physical_pointer::<u64>(table).add(((va >> shift) & 511) as usize))
            };
            if entry & PRESENT == 0 {
                exists = false;
                break;
            }
            assert!(entry & USER != 0 && entry & HUGE == 0);
            table = entry & ADDRESS_MASK;
        }
        if exists {
            unsafe {
                write_volatile(
                    physical_pointer::<u64>(table).add(((va >> 12) & 511) as usize),
                    0,
                )
            };
        }
    }
    MAPPING_LOCK.store(false, Ordering::Release);
    // The bootstrap currently admits one Linux CPU. Complete the private
    // shootdown before Linux can free backing pages; keep page-table frames.
    super::smp::synchronize_loader_mappings();
    0
}
