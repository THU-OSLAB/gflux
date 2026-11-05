use core::arch::asm;

const PAGE_SIZE: u64 = 4096;
const CR3_PCID_MASK: u64 = PAGE_SIZE - 1;
const CR3_ROOT_MASK: u64 = !CR3_PCID_MASK;
const CR4_PCIDE: u64 = 1 << 17;
const CR4_PGE: u64 = 1 << 7;
const CR3_NO_FLUSH: u64 = 1 << 63;
const CPUID_PCID: u32 = 1 << 17;
const CPUID_STRUCTURED_FEATURES: u32 = 7;
const CPUID_INVPCID: u32 = 1 << 10;
const ORIGINAL_PCID: u16 = 0;

#[derive(Clone, Copy)]
pub(crate) enum Invalidation {
    Image {
        owner: u64,
        address: u64,
    },
    All {
        owner: u64,
    },
    Private {
        owner: u64,
        handle: u64,
        root: u64,
        generation: u64,
        start: u64,
        end: u64,
    },
}

impl Invalidation {
    pub(crate) fn owner(self) -> u64 {
        match self {
            Self::All { owner } | Self::Private { owner, .. } | Self::Image { owner, .. } => owner,
        }
    }

    pub(crate) fn apply(self) {
        if let Self::Image { owner, address } = self {
            let capabilities = LOCAL_TLB.access().with(|local| (local.pcid, local.invpcid));
            if capabilities.0 && capabilities.1 {
                with_cache(owner, |cache, base| {
                    cache.image_changed(owner, |tag| invalidate_address(tag + base, address));
                });
                return;
            }
        }
        if let Self::Private {
            owner,
            handle,
            root,
            generation,
            start,
            end,
        } = self
        {
            let capabilities = LOCAL_TLB.access().with(|local| (local.pcid, local.invpcid));
            let done = capabilities.0
                && capabilities.1
                && with_cache(owner, |cache, base| {
                    cache.fence(owner, handle, root, generation, |tag, previous| {
                        let tag = tag + base;
                        if let Some(pages) =
                            crate::mm::pcid::invalidation_pages(previous, generation, start, end)
                        {
                            let cr3 = read_cr3();
                            let current = cr3 & CR3_ROOT_MASK == root
                                && cr3 & CR3_PCID_MASK == u64::from(tag);
                            for page in 0..pages {
                                let address = start + page * PAGE_SIZE;
                                if current {
                                    unsafe {
                                        asm!("invlpg [{}]", in(reg) address,
                                             options(nostack, preserves_flags));
                                    }
                                } else {
                                    invalidate_address(tag, address);
                                }
                            }
                        } else {
                            invalidate_pcid(tag);
                        }
                    })
                });
            if done {
                return;
            }
        }
        // Shared mappings, unavailable instructions or an untracked tag must
        // invalidate conservatively, never acknowledge on a guessed PCID.
        flush_all_for(self.owner());
    }
}

#[repr(C, align(16))]
struct InvpcidDescriptor {
    pcid: u64,
    address: u64,
}

unsafe extern "C" {
    fn gflux_invpcid_address(descriptor: *const InvpcidDescriptor);
    fn gflux_invpcid_single_context(descriptor: *const InvpcidDescriptor);
    fn gflux_invpcid_all_contexts(descriptor: *const InvpcidDescriptor);
}

struct CpuTlb {
    cache: crate::mm::pcid::PcidCache<8>,
    pcid: bool,
    invpcid: bool,
}

crate::cpu::percpu::def_percpu! {
static LOCAL_TLB: CpuTlb = CpuTlb {
    cache: crate::mm::pcid::PcidCache::new(),
    pcid: false,
    invpcid: false,
};
}

fn with_cache<T>(
    owner: u64,
    operation: impl FnOnce(&mut crate::mm::pcid::PcidCache<8>, u16) -> T,
) -> T {
    if let Some(resident) = crate::instance::cpu(owner, crate::cpu::smp::local_state().id())
        && let Some(base) = resident.pcid_base()
    {
        // SAFETY: this cache belongs to this pinned worker, including when
        // an incoming fence targets a suspended resident on the same worker.
        return resident.pcid().with_mut(|cache| operation(cache, base));
    }
    LOCAL_TLB
        .access()
        .with_mut(|local| operation(&mut local.cache, 0))
}

fn with_local<T>(operation: impl FnOnce(&mut CpuTlb) -> T) -> T {
    LOCAL_TLB.access().with_mut(operation)
}

pub fn init_cpu() {
    let caps = capabilities();
    if caps.pcid {
        enable_pcid();
    }
    with_local(|local| {
        local.cache.clear();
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

pub(crate) fn enable_pcid() {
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
    unsafe { bind_root(owner, handle, root, generation, true) };
}

/// R0 dispatch restores a resident without a new R3 MM operation. Keep those
/// binds in CPU residency statistics rather than the R3 MM path counters.
pub(crate) unsafe fn resume_root(owner: u64, handle: u64, root: u64, generation: u64) {
    unsafe { bind_root(owner, handle, root, generation, false) };
}

unsafe fn bind_root(owner: u64, handle: u64, root: u64, generation: u64, observe: bool) {
    if !LOCAL_TLB.access().with(|local| local.pcid) {
        unsafe { load_cr3(root, ORIGINAL_PCID) };
        if observe {
            crate::cpu::smp::count_path(crate::abi::PathCounter::Cr3Flushes);
        }
        return;
    }
    let (activation, base) = with_cache(owner, |cache, base| {
        let activation = if handle == 0 {
            cache.activate_kernel(owner, root)
        } else {
            cache.activate(owner, handle, root, generation)
        };
        (activation, base)
    });
    let value =
        root | u64::from(activation.pcid + base) | if activation.retain { CR3_NO_FLUSH } else { 0 };
    unsafe { asm!("mov cr3, {}", in(reg) value, options(nostack, preserves_flags)) };
    if observe {
        crate::cpu::smp::count_path(if activation.retain {
            crate::abi::PathCounter::PcidHits
        } else {
            crate::abi::PathCounter::Cr3Flushes
        });
    }
}

/// Shared R3 kernel mappings require every tag in its namespace to be revoked.
/// Native R3 leaves exclude GLOBAL; R0-owned mapping changes revoke all tags.
/// Inactive private roots need no IPI: their generation forces a flush on bind.
fn flush_all_for(owner: u64) {
    // R3 kernel mappings are shared only within that instance. Revoke its
    // complete PCID namespace without evicting unrelated residents' roots.
    if owner != 0 && LOCAL_TLB.access().with(|local| local.pcid && local.invpcid) {
        with_cache(owner, |cache, base| {
            cache.invalidate_namespace(|tag| invalidate_pcid(tag + base))
        });
        crate::cpu::smp::count_owner_path(owner, crate::abi::PathCounter::TlbAllFlushes);
        return;
    }
    let local = LOCAL_TLB.access();
    if local.with(|state| state.invpcid) {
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
    local.with_mut(|state| state.cache.invalidate_all());
    for &resident in crate::sched::local_entries() {
        resident.pcid().with_mut(|cache| cache.invalidate_all());
    }
    crate::cpu::smp::count_owner_path(owner, crate::abi::PathCounter::TlbAllFlushes);
}

pub(crate) unsafe fn load_cr3(root: u64, pcid: u16) {
    assert!(root != 0 && root.is_multiple_of(PAGE_SIZE));
    assert!(u64::from(pcid) <= CR3_PCID_MASK);
    let value = root | u64::from(pcid);
    unsafe { asm!("mov cr3, {}", in(reg) value, options(nostack, preserves_flags)) };
}

pub(crate) fn invalidate_pcid(pcid: u16) {
    let descriptor = InvpcidDescriptor {
        pcid: u64::from(pcid),
        address: 0,
    };
    unsafe { gflux_invpcid_single_context(&descriptor) };
}

fn invalidate_address(pcid: u16, address: u64) {
    let descriptor = InvpcidDescriptor {
        pcid: u64::from(pcid),
        address,
    };
    unsafe { gflux_invpcid_address(&descriptor) };
}
