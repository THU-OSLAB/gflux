//! Fixed-core allocation owned by the pinned sidecar.

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

const OWNER_FREE: u32 = 0;
const OWNER_OFFLINE: u32 = u32::MAX - 1;
const OWNER_SIDECAR: u32 = u32::MAX;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct CoreLease {
    pub owner: u32,
    pub cores: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum CoreAllocError {
    AlreadyInitialized,
    InvalidOnlineMask,
    InvalidSidecar,
    InvalidOwner,
    InvalidCount,
    InsufficientCores,
    InvalidLease,
}

pub struct CoreAllocator<const CORES: usize> {
    locked: AtomicBool,
    initialized: AtomicBool,
    owners: [AtomicU32; CORES],
}

impl<const CORES: usize> CoreAllocator<CORES> {
    pub const fn new() -> Self {
        assert!(CORES > 0 && CORES <= u64::BITS as usize);
        Self {
            locked: AtomicBool::new(false),
            initialized: AtomicBool::new(false),
            owners: [const { AtomicU32::new(OWNER_OFFLINE) }; CORES],
        }
    }

    pub fn initialize(&self, online: u64, sidecar: u8) -> Result<(), CoreAllocError> {
        let _guard = self.lock();
        if self.initialized.load(Ordering::Relaxed) {
            return Err(CoreAllocError::AlreadyInitialized);
        }
        let valid_mask = if CORES == u64::BITS as usize {
            u64::MAX
        } else {
            (1_u64 << CORES) - 1
        };
        if online == 0 || online & !valid_mask != 0 {
            return Err(CoreAllocError::InvalidOnlineMask);
        }
        let sidecar_bit = 1_u64
            .checked_shl(u32::from(sidecar))
            .filter(|bit| online & bit != 0)
            .ok_or(CoreAllocError::InvalidSidecar)?;

        for (core, owner) in self.owners.iter().enumerate() {
            let bit = 1_u64 << core;
            let value = if bit == sidecar_bit {
                OWNER_SIDECAR
            } else if online & bit != 0 {
                OWNER_FREE
            } else {
                OWNER_OFFLINE
            };
            owner.store(value, Ordering::Relaxed);
        }
        self.initialized.store(true, Ordering::Release);
        Ok(())
    }

    pub fn allocate(&self, owner: u32, count: u8) -> Result<CoreLease, CoreAllocError> {
        if owner == OWNER_FREE || owner >= OWNER_OFFLINE {
            return Err(CoreAllocError::InvalidOwner);
        }
        if count == 0 {
            return Err(CoreAllocError::InvalidCount);
        }

        let _guard = self.lock();
        let mut mask = 0_u64;
        let mut remaining = count;
        for (core, current) in self.owners.iter().enumerate() {
            if remaining != 0 && current.load(Ordering::Relaxed) == OWNER_FREE {
                current.store(owner, Ordering::Relaxed);
                mask |= 1_u64 << core;
                remaining -= 1;
            }
        }
        if remaining != 0 {
            for (core, current) in self.owners.iter().enumerate() {
                if mask & (1_u64 << core) != 0 {
                    current.store(OWNER_FREE, Ordering::Relaxed);
                }
            }
            return Err(CoreAllocError::InsufficientCores);
        }
        Ok(CoreLease { owner, cores: mask })
    }

    pub fn release(&self, lease: CoreLease) -> Result<(), CoreAllocError> {
        if lease.cores == 0 || lease.owner == OWNER_FREE || lease.owner >= OWNER_OFFLINE {
            return Err(CoreAllocError::InvalidLease);
        }
        let _guard = self.lock();
        for (core, current) in self.owners.iter().enumerate() {
            if lease.cores & (1_u64 << core) != 0 && current.load(Ordering::Relaxed) != lease.owner
            {
                return Err(CoreAllocError::InvalidLease);
            }
        }
        for (core, current) in self.owners.iter().enumerate() {
            if lease.cores & (1_u64 << core) != 0 {
                current.store(OWNER_FREE, Ordering::Relaxed);
            }
        }
        Ok(())
    }

    pub fn owner(&self, core: u8) -> Option<u32> {
        self.owners
            .get(usize::from(core))
            .map(|owner| owner.load(Ordering::Acquire))
    }

    fn lock(&self) -> CoreAllocGuard<'_> {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            core::hint::spin_loop();
        }
        CoreAllocGuard(&self.locked)
    }
}

impl<const CORES: usize> Default for CoreAllocator<CORES> {
    fn default() -> Self {
        Self::new()
    }
}

struct CoreAllocGuard<'a>(&'a AtomicBool);

impl Drop for CoreAllocGuard<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const ONLINE_FOUR: u64 = 0b1111;

    #[test]
    fn reserves_sidecar_and_allocates_distinct_instances() {
        let allocator = CoreAllocator::<8>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 1).unwrap();
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
        assert_eq!(first.cores, 0b0110);
        assert_eq!(second.cores, 0b1000);
    }

    #[test]
    fn rolls_back_partial_allocation() {
        let allocator = CoreAllocator::<4>::new();
        allocator.initialize(0b0011, 0).unwrap();
        assert_eq!(
            allocator.allocate(1, 2),
            Err(CoreAllocError::InsufficientCores)
        );
        assert_eq!(allocator.allocate(2, 1).unwrap().cores, 0b0010);
    }

    #[test]
    fn rejects_cross_instance_release() {
        let allocator = CoreAllocator::<4>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let lease = allocator.allocate(1, 2).unwrap();
        assert_eq!(
            allocator.release(CoreLease {
                owner: 2,
                cores: lease.cores,
            }),
            Err(CoreAllocError::InvalidLease)
        );
        assert_eq!(allocator.release(lease), Ok(()));
    }

    #[test]
    fn validates_online_and_sidecar_masks() {
        let allocator = CoreAllocator::<4>::new();
        assert_eq!(
            allocator.initialize(1 << 6, 0),
            Err(CoreAllocError::InvalidOnlineMask)
        );
        assert_eq!(
            allocator.initialize(ONLINE_FOUR, 4),
            Err(CoreAllocError::InvalidSidecar)
        );
    }
}
