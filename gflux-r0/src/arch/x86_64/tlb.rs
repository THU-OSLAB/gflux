use core::arch::asm;
use core::cell::UnsafeCell;
use core::ptr::copy_nonoverlapping;

use gflux_r0::address_space::AddressSpaceTable;

const PAGE_SIZE: u64 = 4096;
const PAGE_TABLE_ENTRIES: usize = 512;
const CR3_PCID_MASK: u64 = PAGE_SIZE - 1;
const CR3_ROOT_MASK: u64 = !CR3_PCID_MASK;
const CR4_PCIDE: u64 = 1 << 17;
const CR4_PGE: u64 = 1 << 7;
const CR3_NO_FLUSH: u64 = 1 << 63;
const CPUID_PCID: u32 = 1 << 17;
const CPUID_STRUCTURED_FEATURES: u32 = 7;
const CPUID_INVPCID: u32 = 1 << 10;
const ORIGINAL_PCID: u16 = 0;
const ALTERNATE_PCID: u16 = 1;
const SELF_TEST_OWNER: u64 = 1;
const SELF_TEST_VCPU: u8 = 0;

#[repr(C, align(16))]
struct InvpcidDescriptor {
    pcid: u64,
    address: u64,
}

unsafe extern "C" {
    static pml4_table: u64;
    static mut alternate_pml4_table: u64;
    fn gflux_invpcid_single_context(descriptor: *const InvpcidDescriptor);
    fn gflux_invpcid_all_contexts(descriptor: *const InvpcidDescriptor);
}

struct WorkerTlb {
    cache: gflux_r0::pcid::PcidCache<8>,
    pcid: bool,
    invpcid: bool,
}

struct LocalTlb(UnsafeCell<WorkerTlb>);
// Access only the current worker's copy, with hardware interrupts masked.
// No NMI path or remote CPU accesses this object.
unsafe impl Sync for LocalTlb {}

#[used]
#[unsafe(link_section = ".percpu.20.tlb")]
static LOCAL_TLB: LocalTlb = LocalTlb(UnsafeCell::new(WorkerTlb {
    cache: gflux_r0::pcid::PcidCache::new(),
    pcid: false,
    invpcid: false,
}));

fn with_local<T>(operation: impl FnOnce(&mut WorkerTlb) -> T) -> T {
    let flags: u64;
    unsafe { asm!("pushfq", "pop {}", out(reg) flags, options(preserves_flags)) };
    assert_eq!(flags & (1 << 9), 0, "PCID state requires IRQ exclusion");
    // No callbacks, lock waits or interrupt enabling while this borrow lives.
    operation(unsafe { &mut *super::percpu::current(&LOCAL_TLB).0.get() })
}

pub fn init_cpu() {
    let caps = capabilities();
    if caps.pcid {
        enable_pcid();
    }
    with_local(|local| {
        local.pcid = caps.pcid;
        local.invpcid = caps.invpcid;
    });
}

#[derive(Clone, Copy)]
pub struct TlbCapabilities {
    pub pcid: bool,
    pub invpcid: bool,
}

pub fn capabilities() -> TlbCapabilities {
    let basic = core::arch::x86_64::__cpuid(1);
    let max_leaf = core::arch::x86_64::__cpuid(0).eax;
    let invpcid = max_leaf >= CPUID_STRUCTURED_FEATURES
        && core::arch::x86_64::__cpuid_count(CPUID_STRUCTURED_FEATURES, 0).ebx & CPUID_INVPCID != 0;
    TlbCapabilities {
        pcid: basic.ecx & CPUID_PCID != 0,
        invpcid,
    }
}

pub fn self_test() -> TlbCapabilities {
    let caps = capabilities();
    let original_root = read_cr3() & CR3_ROOT_MASK;
    let alternate_root =
        gflux_r0::layout::kernel_physical(core::ptr::addr_of_mut!(alternate_pml4_table) as u64);

    unsafe {
        copy_nonoverlapping(
            core::ptr::addr_of!(pml4_table),
            core::ptr::addr_of_mut!(alternate_pml4_table),
            PAGE_TABLE_ENTRIES,
        );
    }

    let spaces = AddressSpaceTable::<2>::new();
    let original = spaces
        .create(SELF_TEST_OWNER, original_root)
        .expect("failed to create original address space");
    let alternate = spaces
        .create(SELF_TEST_OWNER, alternate_root)
        .expect("failed to create alternate address space");

    if caps.pcid {
        enable_pcid();
    }
    let alternate_frame = spaces
        .activate(alternate, SELF_TEST_VCPU)
        .expect("failed to activate alternate address space");
    unsafe { load_cr3(alternate_frame, if caps.pcid { ALTERNATE_PCID } else { 0 }) };
    assert_eq!(read_cr3() & CR3_ROOT_MASK, alternate_root);
    spaces.deactivate(alternate, SELF_TEST_VCPU).unwrap();

    let original_frame = spaces
        .activate(original, SELF_TEST_VCPU)
        .expect("failed to reactivate original address space");
    unsafe { load_cr3(original_frame, ORIGINAL_PCID) };
    assert_eq!(read_cr3() & CR3_ROOT_MASK, original_root);
    spaces.deactivate(original, SELF_TEST_VCPU).unwrap();

    if caps.pcid && caps.invpcid {
        invalidate_pcid(ALTERNATE_PCID);
    }
    spaces.destroy(alternate).unwrap();
    spaces.destroy(original).unwrap();
    caps
}

fn enable_pcid() {
    let mut cr4: u64;
    unsafe {
        asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
        cr4 |= CR4_PCIDE;
        asm!("mov cr4, {}", in(reg) cr4, options(nomem, nostack, preserves_flags));
    }
}

fn read_cr3() -> u64 {
    let value: u64;
    unsafe { asm!("mov {}, cr3", out(reg) value, options(nomem, nostack, preserves_flags)) };
    value
}

pub fn current_root() -> u64 {
    read_cr3() & CR3_ROOT_MASK
}

/// Intel SDM Vol. 3A 5.10.1/5.10.4: bit 63 can retain a tag only for the same
/// live address space at its observed generation. Reuse always clears bit 63.
/// The caller holds the mm lock through hardware activation and publication.
pub unsafe fn activate_root(owner: u64, handle: u64, root: u64, generation: u64) {
    with_local(|local| {
        if !local.pcid || handle == 0 {
            unsafe { load_cr3(root, ORIGINAL_PCID) };
            super::smp::count_path(gflux_r0::abi::PATH_CR3_FLUSHES);
            return;
        }
        let activation = local.cache.activate(owner, handle, root, generation);
        let value =
            root | u64::from(activation.pcid) | if activation.retain { CR3_NO_FLUSH } else { 0 };
        unsafe { asm!("mov cr3, {}", in(reg) value, options(nostack, preserves_flags)) };
        super::smp::count_path(if activation.retain {
            gflux_r0::abi::PATH_PCID_HITS
        } else {
            gflux_r0::abi::PATH_CR3_FLUSHES
        });
    });
}

/// Shootdowns currently invalidate all local tags (including globals). Merely
/// reloading current CR3 would leave cached roots with stale shared mappings.
/// Inactive private roots need no IPI: their generation forces a flush on bind.
pub fn flush_all() {
    with_local(|local| {
        if local.invpcid {
            let descriptor = InvpcidDescriptor {
                pcid: 0,
                address: 0,
            };
            unsafe { gflux_invpcid_all_contexts(&descriptor) };
        } else {
            // SDM 5.10.4.1: changing PGE invalidates all PCIDs, even if PGE was
            // initially zero. Keep PCIDE and the current CR3/PCID unchanged.
            let cr4: u64;
            unsafe {
                asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
                asm!("mov cr4, {}", in(reg) cr4 ^ CR4_PGE, options(nostack, preserves_flags));
                asm!("mov cr4, {}", in(reg) cr4, options(nostack, preserves_flags));
            }
        }
        local.cache.clear();
        super::smp::count_path(gflux_r0::abi::PATH_TLB_ALL_FLUSHES);
    });
}

unsafe fn load_cr3(root: u64, pcid: u16) {
    assert!(root != 0 && root.is_multiple_of(PAGE_SIZE));
    assert!(u64::from(pcid) <= CR3_PCID_MASK);
    let value = root | u64::from(pcid);
    unsafe { asm!("mov cr3, {}", in(reg) value, options(nostack, preserves_flags)) };
}

fn invalidate_pcid(pcid: u16) {
    let descriptor = InvpcidDescriptor {
        pcid: u64::from(pcid),
        address: 0,
    };
    unsafe { gflux_invpcid_single_context(&descriptor) };
}
