//! Authorized native Linux hardware roots. R3 publishes PTEs; R0 never projects them.
//! Per-address-space locks serialize activation, fencing and destruction.
//! Root registration is serialized separately from per-address-space PTE work.

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
use core::ptr::read_volatile;
use gflux_r0::address_space::{AddressSpaceError, AddressSpaceHandle, AddressSpaceTable};
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
use gflux_r0::layout::physical_pointer;
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
use gflux_r0::mm::PGD_SHIFT;
use gflux_r0::mm::{PAGE_SIZE, USER_END};
use gflux_r0::sync::{CacheAligned, SpinLock};

const MAX_SPACES: usize = 64;
const EINVAL: i64 = -22;
const EPERM: i64 = -1;
const ENOMEM: i64 = -12;
const ESTALE: i64 = -116;
const EBUSY: i64 = -16;

// Different address spaces and different workers must not bounce the same
// cache line when acquiring a slot lock or publishing their active handle.
type SlotLock = CacheAligned<SpinLock<()>>;
const _: () = assert!(size_of::<SlotLock>() == 64);
const _: () = assert!(align_of::<SlotLock>() == 64);

static SPACES: AddressSpaceTable<MAX_SPACES> = AddressSpaceTable::new();
static LOCKS: [SlotLock; MAX_SPACES] = [const { CacheAligned::new(SpinLock::new(())) }; MAX_SPACES];
// The root registry lock is always taken before a slot lock. Create/destroy
// both hold it until the slot's lifetime transition is complete, so no
// atomic access to individual roots is needed.
static ROOTS: SpinLock<[u64; MAX_SPACES]> = SpinLock::new([0; MAX_SPACES]);
// CR3's software shadow belongs only to this CPU. Cross-CPU residency is
// already maintained by SPACES under its slot locks.
crate::percpu::def_percpu! { static ACTIVE: u64 = 0; }

fn decode(raw: u64) -> Result<AddressSpaceHandle, i64> {
    let handle = AddressSpaceHandle::from_raw(raw).ok_or(ESTALE)?;
    if usize::from(handle.slot) >= MAX_SPACES {
        return Err(ESTALE);
    }
    Ok(handle)
}
fn authorize(owner: u64, handle: AddressSpaceHandle) -> Result<(), i64> {
    if owner == 0 || SPACES.owner(handle).map_err(|_| ESTALE)? != owner {
        return Err(EPERM);
    }
    Ok(())
}
fn result(result: Result<(), i64>) -> i64 {
    result.map_or_else(|error| error, |()| 0)
}

pub fn create(owner: u64, root: u64, kernel: u64) -> i64 {
    if owner == 0 || !crate::image::pt_frame(root) || kernel > 1 {
        return EINVAL;
    }
    let mut roots = ROOTS.lock_with(crate::smp::poll_tlb_request);
    if roots.contains(&root) {
        return EBUSY;
    }
    // R3 is part of the TCB and owns page-table construction/publication.
    // Rescanning its freshly initialized PGD is a diagnostic, not protection
    // against App (which cannot enter this gate or write the PT reserve).
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    for index in 0..512 {
        let entry = unsafe { read_volatile(physical_pointer::<u64>(root).add(index)) };
        if index < (USER_END >> PGD_SHIFT) as usize {
            if entry != 0 {
                return EPERM;
            }
        } else if kernel == 0 {
            let template = unsafe {
                read_volatile(physical_pointer::<u64>(crate::image::kernel_root()).add(index))
            };
            // Hardware can set A while an existing root is executing.
            if (entry ^ template) & !(1 << 5) != 0 {
                return EPERM;
            }
        }
    }
    let handle = match SPACES.create(owner, root) {
        Ok(handle) => handle,
        Err(_) => return ENOMEM,
    };
    let _guard = LOCKS[usize::from(handle.slot)].lock_with(crate::smp::poll_tlb_request);
    if kernel == 1 && !crate::image::adopt_kernel_root(root) {
        SPACES.destroy(handle).expect("unpublished root");
        return EPERM;
    }
    roots[usize::from(handle.slot)] = root;
    handle.to_raw() as i64
}

pub fn switch(owner: u64, vcpu: u8, raw: u64) -> i64 {
    result((|| {
        if usize::from(vcpu) >= crate::MAX_CPUS {
            return Err(EINVAL);
        }
        debug_assert_eq!(usize::from(vcpu), crate::smp::syscall_state().id());
        let previous = ACTIVE.access().with(|active| *active);
        if raw != 0 {
            let handle = decode(raw)?;
            let _guard = LOCKS[usize::from(handle.slot)].lock_with(crate::smp::poll_tlb_request);
            authorize(owner, handle)?;
            if previous == raw {
                return Ok(());
            }
            let root = SPACES.activate(handle, vcpu).map_err(|_| ESTALE)?;
            let generation = SPACES.tlb_generation(handle).map_err(|_| ESTALE)?;
            unsafe { crate::tlb::activate_root(owner, raw, root, generation) };
            assert_eq!(crate::tlb::current_root(), root);
            ACTIVE.access().with_mut(|active| *active = raw);
        } else {
            unsafe { crate::tlb::activate_root(owner, 0, crate::image::kernel_root(), 0) };
            ACTIVE.access().with_mut(|active| *active = 0);
        }
        // Retain the old active reference until CR3 has actually changed.
        // A concurrent fence may over-flush, but cannot miss an old user.
        if previous != 0 {
            let old = decode(previous)?;
            let _guard = LOCKS[usize::from(old.slot)].lock_with(crate::smp::poll_tlb_request);
            SPACES
                .deactivate(old, vcpu)
                .expect("old root still referenced");
        }
        Ok(())
    })())
}

pub fn destroy(owner: u64, raw: u64) -> i64 {
    result((|| {
        let handle = decode(raw)?;
        let mut roots = ROOTS.lock_with(crate::smp::poll_tlb_request);
        let _guard = LOCKS[usize::from(handle.slot)].lock_with(crate::smp::poll_tlb_request);
        authorize(owner, handle)?;
        let root = SPACES.root(handle).map_err(|_| ESTALE)?;
        if root == crate::image::kernel_root() {
            return Err(EBUSY);
        }
        SPACES.destroy(handle).map_err(|_| EBUSY)?;
        roots[usize::from(handle.slot)] = 0;
        // R3 owns/reclaims the root after this return, not a second R0 tree.
        Ok(())
    })())
}

/// Diagnostic: compare the actual CR3 with the registered native PGD.
pub fn current_root(owner: u64, vcpu: u8, raw: u64) -> i64 {
    if usize::from(vcpu) >= crate::MAX_CPUS {
        return EINVAL;
    }
    debug_assert_eq!(usize::from(vcpu), crate::smp::syscall_state().id());
    let Ok(handle) = decode(raw) else {
        return ESTALE;
    };
    let _guard = LOCKS[usize::from(handle.slot)].lock_with(crate::smp::poll_tlb_request);
    if let Err(error) = authorize(owner, handle) {
        return error;
    }
    if ACTIVE.access().with(|active| *active) != raw {
        return EBUSY;
    }
    let root = SPACES.root(handle).expect("authorized root");
    assert_eq!(crate::tlb::current_root(), root);
    root as i64
}

pub fn invalidate(owner: u64, vcpu: u8, raw: u64, start: u64, end: u64) -> i64 {
    result((|| {
        if start >= end || !start.is_multiple_of(PAGE_SIZE) || !end.is_multiple_of(PAGE_SIZE) {
            return Err(EINVAL);
        }
        let handle = decode(raw)?;
        let _guard = LOCKS[usize::from(handle.slot)].lock_with(crate::smp::poll_tlb_request);
        let (root, transaction) = {
            let mut space = SPACES
                .authorize(handle, owner)
                .map_err(|error| match error {
                    AddressSpaceError::PermissionDenied => EPERM,
                    _ => ESTALE,
                })?;
            let root = space.root();
            let transaction = if root == crate::image::kernel_root() {
                None
            } else {
                // The gap below vmalloc holds per-mm Shared return tails,
                // not an application mmap range or shared kernel mapping.
                if end > USER_END && !(start >= USER_END && end <= 0x6800_0000_0000) {
                    return Err(EINVAL);
                }
                Some(space.page_table_changed(vcpu).map_err(|_| EBUSY)?)
            };
            (root, transaction)
        }; // Drop metadata guard before remote ACK waits; lifetime lock stays held.
        if let Some(transaction) = transaction {
            crate::smp::synchronize_tlb(
                transaction.active,
                crate::tlb::Invalidation::Private {
                    owner,
                    handle: raw,
                    root,
                    generation: transaction.generation,
                    start,
                    end,
                },
            );
            for cpu in 0..crate::MAX_CPUS {
                if transaction.targets & (1_u64 << cpu) != 0 {
                    SPACES
                        .acknowledge_tlb(handle, cpu as u8, transaction.generation)
                        .expect("completed native table fence");
                }
            }
        } else {
            // Kernel PDPTs are shared by every application root and raw-0
            // worker. All execution CPUs must invalidate before reuse.
            crate::smp::synchronize_loader_mappings();
        }
        Ok(())
    })())
}
