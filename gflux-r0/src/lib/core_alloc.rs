//! Fixed-core allocation owned by the pinned sidecar.

use crate::sync::SpinLock;

const OWNER_FREE: u32 = 0;
const OWNER_OFFLINE: u32 = u32::MAX - 1;
const OWNER_SIDECAR: u32 = u32::MAX;
pub const UNASSIGNED_VCPU: u8 = u8::MAX;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct CoreLease {
    pub owner: u32,
    pub cores: u64,
}

impl CoreLease {
    /// Build an immutable logical-CPU -> pinned-vCPU map at lease setup.
    /// A sender later indexes its r0-owned map without scanning owners or
    /// acquiring the sidecar allocator lock on every IPI.
    pub fn notification_targets<const CORES: usize>(&self) -> Result<[u8; CORES], CoreAllocError> {
        let valid_mask = match CORES {
            1..=63 => (1_u64 << CORES) - 1,
            64 => u64::MAX,
            _ => return Err(CoreAllocError::InvalidLease),
        };
        if self.owner == OWNER_FREE
            || self.owner >= OWNER_OFFLINE
            || self.cores == 0
            || self.cores & !valid_mask != 0
        {
            return Err(CoreAllocError::InvalidLease);
        }
        let mut targets = [UNASSIGNED_VCPU; CORES];
        let mut remaining = self.cores;
        let mut logical = 0;
        while remaining != 0 {
            targets[logical] = remaining.trailing_zeros() as u8;
            remaining &= remaining - 1;
            logical += 1;
        }
        Ok(targets)
    }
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
    state: SpinLock<CoreAllocState<CORES>>,
}

struct CoreAllocState<const CORES: usize> {
    initialized: bool,
    owners: [u32; CORES],
}

impl<const CORES: usize> CoreAllocator<CORES> {
    pub const fn new() -> Self {
        assert!(CORES > 0 && CORES <= u64::BITS as usize);
        Self {
            state: SpinLock::new(CoreAllocState {
                initialized: false,
                owners: [OWNER_OFFLINE; CORES],
            }),
        }
    }

    pub fn initialize(&self, online: u64, sidecar: u8) -> Result<(), CoreAllocError> {
        let mut state = self.state.lock();
        if state.initialized {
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

        for (core, owner) in state.owners.iter_mut().enumerate() {
            let bit = 1_u64 << core;
            let value = if bit == sidecar_bit {
                OWNER_SIDECAR
            } else if online & bit != 0 {
                OWNER_FREE
            } else {
                OWNER_OFFLINE
            };
            *owner = value;
        }
        state.initialized = true;
        Ok(())
    }

    pub fn allocate(&self, owner: u32, count: u8) -> Result<CoreLease, CoreAllocError> {
        if owner == OWNER_FREE || owner >= OWNER_OFFLINE {
            return Err(CoreAllocError::InvalidOwner);
        }
        if count == 0 {
            return Err(CoreAllocError::InvalidCount);
        }

        let mut state = self.state.lock();
        let mut mask = 0_u64;
        let mut remaining = count;
        for (core, current) in state.owners.iter_mut().enumerate() {
            if remaining != 0 && *current == OWNER_FREE {
                *current = owner;
                mask |= 1_u64 << core;
                remaining -= 1;
            }
        }
        if remaining != 0 {
            for (core, current) in state.owners.iter_mut().enumerate() {
                if mask & (1_u64 << core) != 0 {
                    *current = OWNER_FREE;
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
        let mut state = self.state.lock();
        for (core, current) in state.owners.iter().enumerate() {
            if lease.cores & (1_u64 << core) != 0 && *current != lease.owner {
                return Err(CoreAllocError::InvalidLease);
            }
        }
        for (core, current) in state.owners.iter_mut().enumerate() {
            if lease.cores & (1_u64 << core) != 0 {
                *current = OWNER_FREE;
            }
        }
        Ok(())
    }

    pub fn owner(&self, core: u8) -> Option<u32> {
        self.state.lock().owners.get(usize::from(core)).copied()
    }
}

impl<const CORES: usize> Default for CoreAllocator<CORES> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    extern crate std;

    use super::*;
    use std::sync::Arc;
    use std::thread;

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
    fn concurrent_allocations_never_assign_the_same_core() {
        let allocator = Arc::new(CoreAllocator::<8>::new());
        allocator.initialize(0xff, 0).unwrap();
        let mut threads = std::vec::Vec::new();
        for owner in 1..=7 {
            let allocator = Arc::clone(&allocator);
            threads.push(thread::spawn(move || allocator.allocate(owner, 1).unwrap()));
        }
        let mut assigned = 0_u64;
        for thread in threads {
            let lease = thread.join().unwrap();
            assert_eq!(lease.cores.count_ones(), 1);
            assert_eq!(assigned & lease.cores, 0);
            assigned |= lease.cores;
        }
        assert_eq!(assigned, 0xfe);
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

    #[test]
    fn notification_routes_are_instance_local_and_exclude_sidecar() {
        let allocator = CoreAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 2).unwrap();
        assert_eq!(
            first.notification_targets::<8>().unwrap(),
            [
                2,
                3,
                UNASSIGNED_VCPU,
                UNASSIGNED_VCPU,
                UNASSIGNED_VCPU,
                UNASSIGNED_VCPU,
                UNASSIGNED_VCPU,
                UNASSIGNED_VCPU
            ]
        );
        assert_eq!(&second.notification_targets::<8>().unwrap()[..2], &[5, 7]);
        assert_eq!(
            CoreLease {
                owner: 1,
                cores: 1 << 8
            }
            .notification_targets::<8>(),
            Err(CoreAllocError::InvalidLease)
        );
    }
}
