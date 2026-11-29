//! Authorized native Linux hardware roots. guest publishes PTEs; host never projects them.
pub(crate) mod address_space;
pub(crate) use gflux_abi::elf;
pub(crate) mod layout;
pub(crate) mod paging;
pub(crate) mod pcid;
mod policy;
pub(crate) use policy::*;
pub(crate) mod image;
pub(crate) mod shootdown;
pub(crate) mod tlb;

use crate::mm::address_space::{AddressSpaceError, AddressSpaceHandle, AddressSpaceTable};
use crate::mm::layout::physical_pointer;
use crate::sync::OnceValue;
use crate::sync::{CacheAligned, SpinLock, SpinLockGuard};
use core::ops::{Deref, DerefMut};
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
use core::ptr::read_volatile;

// A process tree can have thousands of live mm objects. Keep their fixed host
// metadata bounded while allowing ordinary fork-heavy workloads to run.
const MAX_SPACES: usize = 4096;
const EINVAL: i64 = -22;
const EPERM: i64 = -1;
const ENOMEM: i64 = -12;
const ESTALE: i64 = -116;
const EBUSY: i64 = -16;

// Different address spaces and different CPUs must not bounce the same
// cache line when acquiring a slot lock or publishing their active handle.
type SlotLock = CacheAligned<SpinLock<()>>;
const _: () = assert!(size_of::<SlotLock>() == 64);
const _: () = assert!(align_of::<SlotLock>() == 64);

// The retired startup probes occupied physical 6..8 MiB. Reuse only 6..7 MiB
// for bounded host-only metadata: linker.ld retains the live boot descriptors
// at 7 MiB until every guest CPU enters Linux. The supervisor direct map owns
// the registry's writable alias; guest roots cannot map these metadata pages.
const REGISTRY_START: u64 = 6 * 1024 * 1024;
const REGISTRY_END: u64 = 7 * 1024 * 1024;
const LOCKS_START: u64 = REGISTRY_START + size_of::<AddressSpaceTable<MAX_SPACES>>() as u64;
const ROOTS_START: u64 = LOCKS_START + size_of::<[SlotLock; MAX_SPACES]>() as u64;
const _: () = assert!(LOCKS_START.is_multiple_of(align_of::<SlotLock>() as u64));
const _: () = assert!(ROOTS_START + size_of::<[u64; MAX_SPACES]>() as u64 <= REGISTRY_END);
struct RegistryStorage {
    spaces: &'static AddressSpaceTable<MAX_SPACES>,
    locks: &'static [SlotLock; MAX_SPACES],
}

struct Registry {
    storage: OnceValue<RegistryStorage>,
    roots: SpinLock<()>,
}
static REGISTRY: Registry = Registry {
    storage: OnceValue::new(),
    roots: SpinLock::new(()),
};

fn spaces() -> &'static AddressSpaceTable<MAX_SPACES> {
    REGISTRY
        .storage
        .get()
        .expect("MM registry not initialized")
        .spaces
}

fn locks() -> &'static [SlotLock; MAX_SPACES] {
    REGISTRY
        .storage
        .get()
        .expect("MM registry not initialized")
        .locks
}

// The global lock spans duplicate-root admission and slot lifetime changes.
// Its payload lives in the reclaimed module pages to keep the host image below
// the 2-MiB user payload boundary.

struct RootsGuard<'a> {
    _guard: SpinLockGuard<'a, ()>,
    roots: &'a mut [u64; MAX_SPACES],
}

impl Deref for RootsGuard<'_> {
    type Target = [u64; MAX_SPACES];

    fn deref(&self) -> &Self::Target {
        self.roots
    }
}

impl DerefMut for RootsGuard<'_> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.roots
    }
}

fn roots() -> RootsGuard<'static> {
    assert!(REGISTRY.storage.get().is_some());
    let guard = REGISTRY
        .roots
        .lock_with(crate::mm::shootdown::poll_tlb_request);
    // The only mutable reference is held until its lock guard is dropped.
    let roots = unsafe { &mut *physical_pointer(ROOTS_START) };
    RootsGuard {
        _guard: guard,
        roots,
    }
}

pub fn initialize() {
    assert!(REGISTRY.storage.get().is_none());
    unsafe {
        AddressSpaceTable::<MAX_SPACES>::initialize_at(physical_pointer(REGISTRY_START));
        let pointer = physical_pointer::<SlotLock>(LOCKS_START);
        for index in 0..MAX_SPACES {
            pointer
                .add(index)
                .write(CacheAligned::new(SpinLock::new(())));
        }
        core::ptr::write_bytes(physical_pointer::<u64>(ROOTS_START), 0, MAX_SPACES);
    }
    let storage = RegistryStorage {
        spaces: unsafe { &*physical_pointer(REGISTRY_START) },
        locks: unsafe { &*physical_pointer(LOCKS_START) },
    };
    assert!(REGISTRY.storage.publish(storage).is_ok());
    crate::println!(
        "[gflux-uos] address-space registry ready: slots={}",
        MAX_SPACES
    );
}
// The root registry lock is always taken before a slot lock. Create/destroy
// both hold it until the slot's lifetime transition is complete.
// CR3's software shadow belongs only to this CPU. Cross-CPU residency is
// already maintained by the address-space table under its slot locks.

fn active() -> crate::cpu::percpu::LocalGuard<'static, u64> {
    if let Some(resident) = crate::sched::current() {
        resident.active()
    } else {
        crate::sched::boot_active()
    }
}

fn decode(raw: u64) -> Result<AddressSpaceHandle, i64> {
    let handle = AddressSpaceHandle::from_raw(raw).ok_or(ESTALE)?;
    if usize::from(handle.slot) >= MAX_SPACES {
        return Err(ESTALE);
    }
    Ok(handle)
}

fn authorize(owner: u64, handle: AddressSpaceHandle) -> Result<(), i64> {
    if owner == 0 || spaces().owner(handle).map_err(|_| ESTALE)? != owner {
        return Err(EPERM);
    }
    Ok(())
}

fn result(result: Result<(), i64>) -> i64 {
    result.map_or_else(|error| error, |()| 0)
}

pub fn create(owner: u64, root: u64, kernel: u64) -> i64 {
    if owner == 0 || !crate::mm::image::pt_frame(root) || kernel > 1 {
        return EINVAL;
    }
    let mut roots = roots();
    if roots.contains(&root) {
        return EBUSY;
    }
    // The guest is part of the TCB and owns page-table construction/publication.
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
                read_volatile(physical_pointer::<u64>(crate::mm::image::kernel_root()).add(index))
            };
            // Hardware can set A while an existing root is executing.
            if (entry ^ template) & !(1 << 5) != 0 {
                return EPERM;
            }
        }
    }
    let handle = match spaces().create(owner, root) {
        Ok(handle) => handle,
        Err(_) => return ENOMEM,
    };
    let _guard =
        locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
    if kernel == 1 && !crate::mm::image::adopt_kernel_root(root) {
        spaces().destroy(handle).expect("unpublished root");
        return EPERM;
    }
    roots[usize::from(handle.slot)] = root;
    handle.to_raw() as i64
}

pub fn switch(owner: u64, r0cpu: u8, raw: u64) -> i64 {
    result((|| {
        if usize::from(r0cpu) >= crate::MAX_CPUS {
            return Err(EINVAL);
        }
        debug_assert_eq!(
            usize::from(r0cpu),
            crate::entry::notify::syscall_state().id()
        );
        let previous = active().with(|active| *active);
        if raw != 0 {
            let handle = decode(raw)?;
            let _guard =
                locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
            if owner == 0 {
                return Err(EPERM);
            }
            let mut authority = spaces()
                .authorize(handle, owner)
                .map_err(|error| match error {
                    AddressSpaceError::PermissionDenied => EPERM,
                    _ => ESTALE,
                })?;
            if previous == raw {
                return Ok(());
            }
            let (root, generation) = authority.activate(r0cpu).map_err(|_| ESTALE)?;
            drop(authority);
            unsafe { crate::mm::tlb::activate_root(owner, raw, root, generation) };
            assert_eq!(crate::mm::tlb::current_root(), root);
            active().with_mut(|active| *active = raw);
        } else {
            unsafe { crate::mm::tlb::activate_root(owner, 0, crate::mm::image::kernel_root(), 0) };
            active().with_mut(|active| *active = 0);
        }
        // Retain the old active reference until CR3 has actually changed.
        // A concurrent fence may over-flush, but cannot miss an old user.
        if previous != 0 {
            let old = decode(previous)?;
            let _guard =
                locks()[usize::from(old.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
            spaces()
                .deactivate(old, r0cpu)
                .expect("old root still referenced");
        }
        Ok(())
    })())
}

/// A resident instance retains its active reference while suspended. Restore
/// its root using the current lifetime/generation, never a saved raw CR3.
pub(crate) fn resume_resident(owner: u64, r0cpu: u8) -> i64 {
    result((|| {
        let raw = active().with(|active| *active);
        if raw == 0 {
            unsafe {
                crate::mm::tlb::resume_root(owner, 0, crate::mm::image::kernel_root(), 0);
            }
        } else {
            let handle = decode(raw)?;
            let _guard =
                locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
            let mut authority = spaces().authorize(handle, owner).map_err(|_| ESTALE)?;
            let (root, generation) = authority.activate(r0cpu).map_err(|_| ESTALE)?;
            drop(authority);
            unsafe {
                crate::mm::tlb::resume_root(owner, raw, root, generation);
            }
        }
        Ok(())
    })())
}

pub fn destroy(owner: u64, raw: u64) -> i64 {
    result((|| {
        let handle = decode(raw)?;
        let mut roots = roots();
        let _guard =
            locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
        authorize(owner, handle)?;
        let root = spaces().root(handle).map_err(|_| ESTALE)?;
        if root == crate::mm::image::kernel_root() {
            return Err(EBUSY);
        }
        spaces().destroy(handle).map_err(|_| EBUSY)?;
        roots[usize::from(handle.slot)] = 0;
        // guest owns/reclaims the root after this return, not a second host tree.
        Ok(())
    })())
}

/// Diagnostic: compare the actual CR3 with the registered native PGD.
pub fn current_root(owner: u64, r0cpu: u8, raw: u64) -> i64 {
    if usize::from(r0cpu) >= crate::MAX_CPUS {
        return EINVAL;
    }
    debug_assert_eq!(
        usize::from(r0cpu),
        crate::entry::notify::syscall_state().id()
    );
    let Ok(handle) = decode(raw) else {
        return ESTALE;
    };
    let _guard =
        locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
    if let Err(error) = authorize(owner, handle) {
        return error;
    }
    if active().with(|active| *active) != raw {
        return EBUSY;
    }
    let root = spaces().root(handle).expect("authorized root");
    assert_eq!(crate::mm::tlb::current_root(), root);
    root as i64
}

pub fn invalidate(owner: u64, r0cpu: u8, raw: u64, start: u64, end: u64) -> i64 {
    result((|| {
        if start >= end || !start.is_multiple_of(PAGE_SIZE) || !end.is_multiple_of(PAGE_SIZE) {
            return Err(EINVAL);
        }
        let handle = decode(raw)?;
        let _guard =
            locks()[usize::from(handle.slot)].lock_with(crate::mm::shootdown::poll_tlb_request);
        let (root, transaction) = {
            let mut space = spaces()
                .authorize(handle, owner)
                .map_err(|error| match error {
                    AddressSpaceError::PermissionDenied => EPERM,
                    _ => ESTALE,
                })?;
            let root = space.root();
            let transaction = if root == crate::mm::image::kernel_root() {
                None
            } else {
                // The gap below vmalloc holds per-mm Shared return tails,
                // not an application mmap range or shared kernel mapping.
                if end > USER_END && !(start >= USER_END && end <= 0x6800_0000_0000) {
                    return Err(EINVAL);
                }
                Some(space.page_table_changed(r0cpu).map_err(|_| EBUSY)?)
            };
            (root, transaction)
        }; // Drop metadata guard before remote ACK waits; lifetime lock stays held.
        if let Some(transaction) = transaction {
            crate::mm::shootdown::synchronize_tlb(
                transaction.active,
                crate::mm::tlb::Invalidation::Private {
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
                    spaces()
                        .acknowledge_tlb(handle, cpu as u8, transaction.generation)
                        .expect("completed native table fence");
                }
            }
        } else {
            // Kernel PDPTs are shared by every application root and raw-0
            // CPU. All execution CPUs must invalidate before reuse.
            crate::mm::shootdown::synchronize_loader_mappings();
        }
        Ok(())
    })())
}
