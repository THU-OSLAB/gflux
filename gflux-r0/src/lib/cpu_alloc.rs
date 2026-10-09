//! Cold boot grants. Runtime elasticity is owned by the target r0cpu.
//!
//! This allocator validates deployment placement and installs exclusive boot
//! ownership. It must never be called by the packet-arrival or yield path.

use crate::sync::SpinLock;

const OWNER_FREE: u32 = 0;
const OWNER_OFFLINE: u32 = u32::MAX - 1;
const OWNER_SIDECAR: u32 = u32::MAX;
pub const UNASSIGNED_R0_CPU: u8 = u8::MAX;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct R0CpuLease {
    pub owner: u32,
    pub r0cpu_mask: u64,
}

/// Parse an explicit list of r0cpu IDs (for example `1,3-5`). Physical placement is
/// supplied by the deployment; VM host CPU pinning stays outside R0.
pub fn r0cpu_mask(value: &str) -> Result<u64, R0CpuAllocError> {
    if value.is_empty() {
        return Err(R0CpuAllocError::InvalidLease);
    }
    let mut mask = 0;
    for part in value.split(',') {
        let (first, last) = part.split_once('-').unwrap_or((part, part));
        let parse = |text: &str| {
            if text.is_empty() || !text.bytes().all(|b| b.is_ascii_digit()) {
                return Err(R0CpuAllocError::InvalidLease);
            }
            text.parse::<u8>()
                .map_err(|_| R0CpuAllocError::InvalidLease)
        };
        let first = parse(first)?;
        let last = parse(last)?;
        if first > last || last >= 64 {
            return Err(R0CpuAllocError::InvalidLease);
        }
        for cpu in first..=last {
            let bit = 1_u64 << cpu;
            if mask & bit != 0 {
                return Err(R0CpuAllocError::InvalidLease);
            }
            mask |= bit;
        }
    }
    Ok(mask)
}

impl R0CpuLease {
    /// Build an immutable r3cpu -> r0cpu map at lease setup.
    /// A sender later indexes its r0-owned map without scanning owners or
    /// acquiring the sidecar allocator lock on every IPI.
    pub fn notification_targets<const CPUS: usize>(&self) -> Result<[u8; CPUS], R0CpuAllocError> {
        let valid_mask = match CPUS {
            1..=63 => (1_u64 << CPUS) - 1,
            64 => u64::MAX,
            _ => return Err(R0CpuAllocError::InvalidLease),
        };
        if self.owner == OWNER_FREE
            || self.owner >= OWNER_OFFLINE
            || self.r0cpu_mask == 0
            || self.r0cpu_mask & !valid_mask != 0
        {
            return Err(R0CpuAllocError::InvalidLease);
        }
        let mut targets = [UNASSIGNED_R0_CPU; CPUS];
        let mut remaining = self.r0cpu_mask;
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
pub enum R0CpuAllocError {
    AlreadyInitialized,
    InvalidOnlineMask,
    InvalidSidecar,
    InvalidOwner,
    InvalidCount,
    InsufficientCpus,
    InvalidLease,
    OverlappingCpus,
}

pub struct R0CpuAllocator<const CPUS: usize> {
    state: SpinLock<R0CpuAllocState<CPUS>>,
}

struct R0CpuAllocState<const CPUS: usize> {
    initialized: bool,
    owners: [u32; CPUS],
}

impl<const CPUS: usize> R0CpuAllocator<CPUS> {
    pub const fn new() -> Self {
        assert!(CPUS > 0 && CPUS <= u64::BITS as usize);
        Self {
            state: SpinLock::new(R0CpuAllocState {
                initialized: false,
                owners: [OWNER_OFFLINE; CPUS],
            }),
        }
    }

    pub fn initialize(&self, online: u64, sidecar: u8) -> Result<(), R0CpuAllocError> {
        let mut state = self.state.lock();
        if state.initialized {
            return Err(R0CpuAllocError::AlreadyInitialized);
        }
        let valid_mask = if CPUS == u64::BITS as usize {
            u64::MAX
        } else {
            (1_u64 << CPUS) - 1
        };
        if online == 0 || online & !valid_mask != 0 {
            return Err(R0CpuAllocError::InvalidOnlineMask);
        }
        let sidecar_bit = 1_u64
            .checked_shl(u32::from(sidecar))
            .filter(|bit| online & bit != 0)
            .ok_or(R0CpuAllocError::InvalidSidecar)?;

        for (r0cpu, owner) in state.owners.iter_mut().enumerate() {
            let bit = 1_u64 << r0cpu;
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

    pub fn allocate(&self, owner: u32, count: u8) -> Result<R0CpuLease, R0CpuAllocError> {
        if owner == OWNER_FREE || owner >= OWNER_OFFLINE {
            return Err(R0CpuAllocError::InvalidOwner);
        }
        if count == 0 {
            return Err(R0CpuAllocError::InvalidCount);
        }

        let mut state = self.state.lock();
        let mut mask = 0_u64;
        let mut remaining = count;
        for (r0cpu, current) in state.owners.iter_mut().enumerate() {
            if remaining != 0 && *current == OWNER_FREE {
                *current = owner;
                mask |= 1_u64 << r0cpu;
                remaining -= 1;
            }
        }
        if remaining != 0 {
            for (r0cpu, current) in state.owners.iter_mut().enumerate() {
                if mask & (1_u64 << r0cpu) != 0 {
                    *current = OWNER_FREE;
                }
            }
            return Err(R0CpuAllocError::InsufficientCpus);
        }
        Ok(R0CpuLease {
            owner,
            r0cpu_mask: mask,
        })
    }

    pub fn release(&self, lease: R0CpuLease) -> Result<(), R0CpuAllocError> {
        if lease.r0cpu_mask == 0
            || lease.owner == OWNER_FREE
            || lease.owner >= OWNER_OFFLINE
            || (CPUS < 64 && lease.r0cpu_mask >> CPUS != 0)
        {
            return Err(R0CpuAllocError::InvalidLease);
        }
        let mut state = self.state.lock();
        for (r0cpu, current) in state.owners.iter().enumerate() {
            if lease.r0cpu_mask & (1_u64 << r0cpu) != 0 && *current != lease.owner {
                return Err(R0CpuAllocError::InvalidLease);
            }
        }
        for (r0cpu, current) in state.owners.iter_mut().enumerate() {
            if lease.r0cpu_mask & (1_u64 << r0cpu) != 0 {
                *current = OWNER_FREE;
            }
        }
        Ok(())
    }

    /// Atomically replace the temporary probe lease with explicit boot grants.
    /// The caller has completed bring-up probes; workers remain in boot idle
    /// until their routes, private page tables and entry contexts are ready.
    pub fn install_boot_leases<const INSTANCES: usize>(
        &self,
        probe: R0CpuLease,
        leases: [R0CpuLease; INSTANCES],
    ) -> Result<(), R0CpuAllocError> {
        self.install(probe, leases, false)
    }

    /// Admit resident workers on fixed r0cpus; the first resident starts.
    /// Runtime switching is local and never changes this admission map.
    pub fn install_resident_leases<const INSTANCES: usize>(
        &self,
        probe: R0CpuLease,
        leases: [R0CpuLease; INSTANCES],
    ) -> Result<(), R0CpuAllocError> {
        self.install(probe, leases, true)
    }

    fn install<const INSTANCES: usize>(
        &self,
        probe: R0CpuLease,
        leases: [R0CpuLease; INSTANCES],
        shared: bool,
    ) -> Result<(), R0CpuAllocError> {
        let mut state = self.state.lock();
        if !state.initialized
            || INSTANCES == 0
            || probe.owner == OWNER_FREE
            || probe.owner >= OWNER_OFFLINE
        {
            return Err(R0CpuAllocError::InvalidLease);
        }
        let mut pool = 0;
        for (cpu, &owner) in state.owners.iter().enumerate() {
            if owner != OWNER_OFFLINE && owner != OWNER_SIDECAR {
                if owner != probe.owner {
                    return Err(R0CpuAllocError::InvalidLease);
                }
                pool |= 1_u64 << cpu;
            }
        }
        if probe.r0cpu_mask != pool {
            return Err(R0CpuAllocError::InvalidLease);
        }
        let mut assigned = 0;
        for (index, lease) in leases.iter().enumerate() {
            if lease.owner == OWNER_FREE
                || lease.owner >= OWNER_OFFLINE
                || leases[..index]
                    .iter()
                    .any(|previous| previous.owner == lease.owner)
            {
                return Err(R0CpuAllocError::InvalidOwner);
            }
            if lease.r0cpu_mask == 0 || lease.r0cpu_mask & !pool != 0 {
                return Err(R0CpuAllocError::InvalidLease);
            }
            if !shared && assigned & lease.r0cpu_mask != 0 {
                return Err(R0CpuAllocError::OverlappingCpus);
            }
            assigned |= lease.r0cpu_mask;
        }
        // Everything above is read-only. No failed configuration can expose
        // a partially released or reassigned r0cpu to an instance.
        for (cpu, owner) in state.owners.iter_mut().enumerate() {
            if pool & (1_u64 << cpu) != 0 {
                *owner = OWNER_FREE;
            }
            for lease in &leases {
                if lease.r0cpu_mask & (1_u64 << cpu) != 0 {
                    *owner = lease.owner;
                    break;
                }
            }
        }
        Ok(())
    }

    pub fn owner(&self, r0cpu: u8) -> Option<u32> {
        self.state.lock().owners.get(usize::from(r0cpu)).copied()
    }
}

impl<const CPUS: usize> Default for R0CpuAllocator<CPUS> {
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
    fn resident_admission_preserves_each_worker_map_on_shared_r0cpus() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let probe = allocator.allocate(1, 4).unwrap();
        let lc = R0CpuLease {
            owner: 1,
            r0cpu_mask: 0b10000100,
        };
        let be = R0CpuLease {
            owner: 2,
            r0cpu_mask: 0b10100100,
        };
        allocator.install_resident_leases(probe, [lc, be]).unwrap();
        assert_eq!(&lc.notification_targets::<8>().unwrap()[..2], &[2, 7]);
        assert_eq!(&be.notification_targets::<8>().unwrap()[..3], &[2, 5, 7]);
        assert_eq!(allocator.owner(2), Some(1));
        assert_eq!(allocator.owner(5), Some(2));
        assert_eq!(allocator.owner(7), Some(1));
        assert_eq!(allocator.owner(3), Some(OWNER_FREE));
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
    }

    #[test]
    fn sharing_never_admits_an_offline_or_clock_cpu() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(0b1111, 0).unwrap();
        let probe = allocator.allocate(1, 3).unwrap();
        let lc = R0CpuLease {
            owner: 1,
            r0cpu_mask: 0b0110,
        };
        for invalid in [0b0111, 1 << 6] {
            let be = R0CpuLease {
                owner: 2,
                r0cpu_mask: invalid,
            };
            assert_eq!(
                allocator.install_resident_leases(probe, [lc, be]),
                Err(R0CpuAllocError::InvalidLease)
            );
            for cpu in 1..4 {
                assert_eq!(allocator.owner(cpu), Some(1));
            }
        }
    }

    #[test]
    fn explicit_boot_placement_supports_sparse_cpu_ids_and_idle_capacity() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let probe = allocator.allocate(1, 4).unwrap();
        let lc = R0CpuLease {
            owner: 1,
            r0cpu_mask: r0cpu_mask("2,7").unwrap(),
        };
        let be = R0CpuLease {
            owner: 2,
            r0cpu_mask: r0cpu_mask("5").unwrap(),
        };
        allocator.install_boot_leases(probe, [lc, be]).unwrap();
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
        assert_eq!(allocator.owner(3), Some(OWNER_FREE));
        assert_eq!(allocator.owner(5), Some(2));
        assert_eq!(&lc.notification_targets::<8>().unwrap()[..2], &[2, 7]);
        assert_eq!(&be.notification_targets::<8>().unwrap()[..1], &[5]);
    }

    #[test]
    fn rejected_boot_plan_keeps_the_entire_probe_lease() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(0xff, 0).unwrap();
        let probe = allocator.allocate(1, 7).unwrap();
        let valid = R0CpuLease {
            owner: 1,
            r0cpu_mask: 0b0110,
        };
        for (second, error) in [
            (
                R0CpuLease {
                    owner: 2,
                    r0cpu_mask: 0b1100,
                },
                R0CpuAllocError::OverlappingCpus,
            ),
            (
                R0CpuLease {
                    owner: 2,
                    r0cpu_mask: 1,
                },
                R0CpuAllocError::InvalidLease,
            ),
            (
                R0CpuLease {
                    owner: 2,
                    r0cpu_mask: 1 << 8,
                },
                R0CpuAllocError::InvalidLease,
            ),
            (
                R0CpuLease {
                    owner: 2,
                    r0cpu_mask: 0,
                },
                R0CpuAllocError::InvalidLease,
            ),
            (
                R0CpuLease {
                    owner: 1,
                    r0cpu_mask: 0b1000,
                },
                R0CpuAllocError::InvalidOwner,
            ),
        ] {
            assert_eq!(
                allocator.install_boot_leases(probe, [valid, second]),
                Err(error)
            );
            for cpu in 1..8 {
                assert_eq!(allocator.owner(cpu), Some(probe.owner));
            }
        }
        let be = R0CpuLease {
            owner: 2,
            r0cpu_mask: 0b1000,
        };
        assert_eq!(allocator.install_boot_leases(probe, [valid, be]), Ok(()));
    }

    #[test]
    fn cpu_lists_reject_ambiguous_or_out_of_range_placement() {
        assert_eq!(r0cpu_mask("1,3-5,63"), Ok(0b111010 | (1_u64 << 63)));
        assert_eq!(r0cpu_mask("0-63"), Ok(u64::MAX));
        for input in [
            "", "1,", ",1", "1,,2", "2-1", "1-2-3", "64", "0-64", "1,1", "1-3,2", " 1", "+1", "-1",
            "256",
        ] {
            assert_eq!(
                r0cpu_mask(input),
                Err(R0CpuAllocError::InvalidLease),
                "{input}"
            );
        }
    }

    #[test]
    fn out_of_range_release_does_not_free_a_valid_subset() {
        let allocator = R0CpuAllocator::<4>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let lease = allocator.allocate(1, 2).unwrap();
        assert_eq!(
            allocator.release(R0CpuLease {
                r0cpu_mask: lease.r0cpu_mask | (1 << 8),
                ..lease
            }),
            Err(R0CpuAllocError::InvalidLease)
        );
        assert_eq!(allocator.owner(1), Some(1));
        assert_eq!(allocator.owner(2), Some(1));
    }

    #[test]
    fn reserves_sidecar_and_allocates_distinct_instances() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 1).unwrap();
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
        assert_eq!(first.r0cpu_mask, 0b0110);
        assert_eq!(second.r0cpu_mask, 0b1000);
    }

    #[test]
    fn concurrent_allocations_never_assign_the_same_r0cpu() {
        let allocator = Arc::new(R0CpuAllocator::<8>::new());
        allocator.initialize(0xff, 0).unwrap();
        let mut threads = std::vec::Vec::new();
        for owner in 1..=7 {
            let allocator = Arc::clone(&allocator);
            threads.push(thread::spawn(move || allocator.allocate(owner, 1).unwrap()));
        }
        let mut assigned = 0_u64;
        for thread in threads {
            let lease = thread.join().unwrap();
            assert_eq!(lease.r0cpu_mask.count_ones(), 1);
            assert_eq!(assigned & lease.r0cpu_mask, 0);
            assigned |= lease.r0cpu_mask;
        }
        assert_eq!(assigned, 0xfe);
    }

    #[test]
    fn rolls_back_partial_allocation() {
        let allocator = R0CpuAllocator::<4>::new();
        allocator.initialize(0b0011, 0).unwrap();
        assert_eq!(
            allocator.allocate(1, 2),
            Err(R0CpuAllocError::InsufficientCpus)
        );
        assert_eq!(allocator.allocate(2, 1).unwrap().r0cpu_mask, 0b0010);
    }

    #[test]
    fn rejects_cross_instance_release() {
        let allocator = R0CpuAllocator::<4>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let lease = allocator.allocate(1, 2).unwrap();
        assert_eq!(
            allocator.release(R0CpuLease {
                owner: 2,
                r0cpu_mask: lease.r0cpu_mask,
            }),
            Err(R0CpuAllocError::InvalidLease)
        );
        assert_eq!(allocator.release(lease), Ok(()));
    }

    #[test]
    fn validates_online_and_sidecar_masks() {
        let allocator = R0CpuAllocator::<4>::new();
        assert_eq!(
            allocator.initialize(1 << 6, 0),
            Err(R0CpuAllocError::InvalidOnlineMask)
        );
        assert_eq!(
            allocator.initialize(ONLINE_FOUR, 4),
            Err(R0CpuAllocError::InvalidSidecar)
        );
    }

    #[test]
    fn notification_routes_are_instance_local_and_exclude_sidecar() {
        let allocator = R0CpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 2).unwrap();
        assert_eq!(
            first.notification_targets::<8>().unwrap(),
            [
                2,
                3,
                UNASSIGNED_R0_CPU,
                UNASSIGNED_R0_CPU,
                UNASSIGNED_R0_CPU,
                UNASSIGNED_R0_CPU,
                UNASSIGNED_R0_CPU,
                UNASSIGNED_R0_CPU
            ]
        );
        assert_eq!(&second.notification_targets::<8>().unwrap()[..2], &[5, 7]);
        assert_eq!(
            R0CpuLease {
                owner: 1,
                r0cpu_mask: 1 << 8
            }
            .notification_targets::<8>(),
            Err(R0CpuAllocError::InvalidLease)
        );
    }
}
