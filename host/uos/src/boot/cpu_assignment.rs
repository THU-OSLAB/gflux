//! Cold boot grants. Runtime elasticity is owned by the target host_cpu.
//!
//! This allocator validates deployment placement and installs exclusive boot
//! ownership. It must never be called by the packet-arrival or yield path.

use crate::sync::lock::SpinLock;

const OWNER_FREE: u32 = 0;
const OWNER_OFFLINE: u32 = u32::MAX - 1;
const OWNER_SIDECAR: u32 = u32::MAX;
pub const UNASSIGNED_HOST_CPU: u8 = u8::MAX;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct CpuAssignment {
    pub owner: u32,
    pub host_cpu_mask: u64,
}

/// Parse an explicit list of host_cpu IDs (for example `1,3-5`). Physical placement is
/// supplied by the deployment; VM host CPU pinning stays outside the host implementation.
pub fn host_cpu_mask(value: &str) -> Result<u64, HostCpuAllocError> {
    if value.is_empty() {
        return Err(HostCpuAllocError::InvalidAssignment);
    }
    let mut mask = 0;
    for part in value.split(',') {
        let (first, last) = part.split_once('-').unwrap_or((part, part));
        let parse = |text: &str| {
            if text.is_empty() || !text.bytes().all(|b| b.is_ascii_digit()) {
                return Err(HostCpuAllocError::InvalidAssignment);
            }
            text.parse::<u8>()
                .map_err(|_| HostCpuAllocError::InvalidAssignment)
        };
        let first = parse(first)?;
        let last = parse(last)?;
        if first > last || last >= 64 {
            return Err(HostCpuAllocError::InvalidAssignment);
        }
        for cpu in first..=last {
            let bit = 1_u64 << cpu;
            if mask & bit != 0 {
                return Err(HostCpuAllocError::InvalidAssignment);
            }
            mask |= bit;
        }
    }
    Ok(mask)
}

impl CpuAssignment {
    /// Build an immutable guest_cpu -> host_cpu map at assignment setup.
    /// A sender later indexes its host-owned map without scanning owners or
    /// acquiring the sidecar allocator lock on every IPI.
    pub fn notification_targets<const CPUS: usize>(&self) -> Result<[u8; CPUS], HostCpuAllocError> {
        let valid_mask = match CPUS {
            1..=63 => (1_u64 << CPUS) - 1,
            64 => u64::MAX,
            _ => return Err(HostCpuAllocError::InvalidAssignment),
        };
        if self.owner == OWNER_FREE
            || self.owner >= OWNER_OFFLINE
            || self.host_cpu_mask == 0
            || self.host_cpu_mask & !valid_mask != 0
        {
            return Err(HostCpuAllocError::InvalidAssignment);
        }
        let mut targets = [UNASSIGNED_HOST_CPU; CPUS];
        let mut remaining = self.host_cpu_mask;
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
pub enum HostCpuAllocError {
    AlreadyInitialized,
    InvalidOnlineMask,
    InvalidSidecar,
    InvalidOwner,
    InvalidCount,
    InsufficientCpus,
    InvalidAssignment,
    OverlappingCpus,
}

pub struct HostCpuAllocator<const CPUS: usize> {
    state: SpinLock<HostCpuAllocState<CPUS>>,
}

struct HostCpuAllocState<const CPUS: usize> {
    initialized: bool,
    owners: [u32; CPUS],
}

impl<const CPUS: usize> HostCpuAllocator<CPUS> {
    pub const fn new() -> Self {
        assert!(CPUS > 0 && CPUS <= u64::BITS as usize);
        Self {
            state: SpinLock::new(HostCpuAllocState {
                initialized: false,
                owners: [OWNER_OFFLINE; CPUS],
            }),
        }
    }

    pub fn initialize(&self, online: u64, sidecar: u8) -> Result<(), HostCpuAllocError> {
        let mut state = self.state.lock();
        if state.initialized {
            return Err(HostCpuAllocError::AlreadyInitialized);
        }
        let valid_mask = if CPUS == u64::BITS as usize {
            u64::MAX
        } else {
            (1_u64 << CPUS) - 1
        };
        if online == 0 || online & !valid_mask != 0 {
            return Err(HostCpuAllocError::InvalidOnlineMask);
        }
        let sidecar_bit = 1_u64
            .checked_shl(u32::from(sidecar))
            .filter(|bit| online & bit != 0)
            .ok_or(HostCpuAllocError::InvalidSidecar)?;

        for (host_cpu, owner) in state.owners.iter_mut().enumerate() {
            let bit = 1_u64 << host_cpu;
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

    pub fn allocate(&self, owner: u32, count: u8) -> Result<CpuAssignment, HostCpuAllocError> {
        if owner == OWNER_FREE || owner >= OWNER_OFFLINE {
            return Err(HostCpuAllocError::InvalidOwner);
        }
        if count == 0 {
            return Err(HostCpuAllocError::InvalidCount);
        }

        let mut state = self.state.lock();
        let mut mask = 0_u64;
        let mut remaining = count;
        for (host_cpu, current) in state.owners.iter_mut().enumerate() {
            if remaining != 0 && *current == OWNER_FREE {
                *current = owner;
                mask |= 1_u64 << host_cpu;
                remaining -= 1;
            }
        }
        if remaining != 0 {
            for (host_cpu, current) in state.owners.iter_mut().enumerate() {
                if mask & (1_u64 << host_cpu) != 0 {
                    *current = OWNER_FREE;
                }
            }
            return Err(HostCpuAllocError::InsufficientCpus);
        }
        Ok(CpuAssignment {
            owner,
            host_cpu_mask: mask,
        })
    }

    pub fn install_slice(
        &self,
        probe: CpuAssignment,
        assignments: &[CpuAssignment],
        shared: bool,
    ) -> Result<(), HostCpuAllocError> {
        let mut state = self.state.lock();
        if !state.initialized
            || assignments.is_empty()
            || probe.owner == OWNER_FREE
            || probe.owner >= OWNER_OFFLINE
        {
            return Err(HostCpuAllocError::InvalidAssignment);
        }
        let mut pool = 0;
        for (cpu, &owner) in state.owners.iter().enumerate() {
            if owner != OWNER_OFFLINE && owner != OWNER_SIDECAR {
                if owner != probe.owner {
                    return Err(HostCpuAllocError::InvalidAssignment);
                }
                pool |= 1_u64 << cpu;
            }
        }
        if probe.host_cpu_mask != pool {
            return Err(HostCpuAllocError::InvalidAssignment);
        }
        let mut assigned = 0;
        for (index, assignment) in assignments.iter().enumerate() {
            if assignment.owner == OWNER_FREE
                || assignment.owner >= OWNER_OFFLINE
                || assignments[..index]
                    .iter()
                    .any(|previous| previous.owner == assignment.owner)
            {
                return Err(HostCpuAllocError::InvalidOwner);
            }
            if assignment.host_cpu_mask == 0 || assignment.host_cpu_mask & !pool != 0 {
                return Err(HostCpuAllocError::InvalidAssignment);
            }
            if !shared && assigned & assignment.host_cpu_mask != 0 {
                return Err(HostCpuAllocError::OverlappingCpus);
            }
            assigned |= assignment.host_cpu_mask;
        }
        // Everything above is read-only. No failed configuration can expose
        // a partially released or reassigned host_cpu to an instance.
        for (cpu, owner) in state.owners.iter_mut().enumerate() {
            if pool & (1_u64 << cpu) != 0 {
                *owner = OWNER_FREE;
            }
            for assignment in assignments {
                if assignment.host_cpu_mask & (1_u64 << cpu) != 0 {
                    *owner = assignment.owner;
                    break;
                }
            }
        }
        Ok(())
    }
}

impl<const CPUS: usize> Default for HostCpuAllocator<CPUS> {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {

    // Helpers for the host model tests, absent from the host runtime API.
    impl<const CPUS: usize> HostCpuAllocator<CPUS> {
        pub fn release(&self, assignment: CpuAssignment) -> Result<(), HostCpuAllocError> {
            if assignment.host_cpu_mask == 0
                || assignment.owner == OWNER_FREE
                || assignment.owner >= OWNER_OFFLINE
                || (CPUS < 64 && assignment.host_cpu_mask >> CPUS != 0)
            {
                return Err(HostCpuAllocError::InvalidAssignment);
            }
            let mut state = self.state.lock();
            for (host_cpu, current) in state.owners.iter().enumerate() {
                if assignment.host_cpu_mask & (1_u64 << host_cpu) != 0
                    && *current != assignment.owner
                {
                    return Err(HostCpuAllocError::InvalidAssignment);
                }
            }
            for (host_cpu, current) in state.owners.iter_mut().enumerate() {
                if assignment.host_cpu_mask & (1_u64 << host_cpu) != 0 {
                    *current = OWNER_FREE;
                }
            }
            Ok(())
        }

        /// Atomically replace the temporary bring-up assignment with explicit
        /// boot grants. The caller has completed bring-up; VM CPUs remain in
        /// the parked context until their routes, private page tables and
        /// entry contexts are ready.
        pub fn install_boot_assignments<const INSTANCES: usize>(
            &self,
            probe: CpuAssignment,
            assignments: [CpuAssignment; INSTANCES],
        ) -> Result<(), HostCpuAllocError> {
            self.install_slice(probe, &assignments, false)
        }

        /// Admit resident guest CPUs on fixed VM CPUs; the first resident starts.
        /// Runtime switching is local and never changes this admission map.
        pub fn install_resident_assignments<const INSTANCES: usize>(
            &self,
            probe: CpuAssignment,
            assignments: [CpuAssignment; INSTANCES],
        ) -> Result<(), HostCpuAllocError> {
            self.install_slice(probe, &assignments, true)
        }

        pub fn owner(&self, host_cpu: u8) -> Option<u32> {
            self.state.lock().owners.get(usize::from(host_cpu)).copied()
        }
    }

    extern crate std;

    use super::*;
    use std::sync::Arc;
    use std::thread;

    const ONLINE_FOUR: u64 = 0b1111;

    #[test]
    fn resident_admission_preserves_each_guest_cpu_map_on_shared_vm_cpus() {
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let probe = allocator.allocate(1, 4).unwrap();
        let lc = CpuAssignment {
            owner: 1,
            host_cpu_mask: 0b10000100,
        };
        let be = CpuAssignment {
            owner: 2,
            host_cpu_mask: 0b10100100,
        };
        allocator
            .install_resident_assignments(probe, [lc, be])
            .unwrap();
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
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(0b1111, 0).unwrap();
        let probe = allocator.allocate(1, 3).unwrap();
        let lc = CpuAssignment {
            owner: 1,
            host_cpu_mask: 0b0110,
        };
        for invalid in [0b0111, 1 << 6] {
            let be = CpuAssignment {
                owner: 2,
                host_cpu_mask: invalid,
            };
            assert_eq!(
                allocator.install_resident_assignments(probe, [lc, be]),
                Err(HostCpuAllocError::InvalidAssignment)
            );
            for cpu in 1..4 {
                assert_eq!(allocator.owner(cpu), Some(1));
            }
        }
    }

    #[test]
    fn explicit_boot_placement_supports_sparse_cpu_ids_and_idle_capacity() {
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let probe = allocator.allocate(1, 4).unwrap();
        let lc = CpuAssignment {
            owner: 1,
            host_cpu_mask: host_cpu_mask("2,7").unwrap(),
        };
        let be = CpuAssignment {
            owner: 2,
            host_cpu_mask: host_cpu_mask("5").unwrap(),
        };
        allocator.install_boot_assignments(probe, [lc, be]).unwrap();
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
        assert_eq!(allocator.owner(3), Some(OWNER_FREE));
        assert_eq!(allocator.owner(5), Some(2));
        assert_eq!(&lc.notification_targets::<8>().unwrap()[..2], &[2, 7]);
        assert_eq!(&be.notification_targets::<8>().unwrap()[..1], &[5]);
    }

    #[test]
    fn rejected_boot_plan_keeps_the_entire_probe_lease() {
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(0xff, 0).unwrap();
        let probe = allocator.allocate(1, 7).unwrap();
        let valid = CpuAssignment {
            owner: 1,
            host_cpu_mask: 0b0110,
        };
        for (second, error) in [
            (
                CpuAssignment {
                    owner: 2,
                    host_cpu_mask: 0b1100,
                },
                HostCpuAllocError::OverlappingCpus,
            ),
            (
                CpuAssignment {
                    owner: 2,
                    host_cpu_mask: 1,
                },
                HostCpuAllocError::InvalidAssignment,
            ),
            (
                CpuAssignment {
                    owner: 2,
                    host_cpu_mask: 1 << 8,
                },
                HostCpuAllocError::InvalidAssignment,
            ),
            (
                CpuAssignment {
                    owner: 2,
                    host_cpu_mask: 0,
                },
                HostCpuAllocError::InvalidAssignment,
            ),
            (
                CpuAssignment {
                    owner: 1,
                    host_cpu_mask: 0b1000,
                },
                HostCpuAllocError::InvalidOwner,
            ),
        ] {
            assert_eq!(
                allocator.install_boot_assignments(probe, [valid, second]),
                Err(error)
            );
            for cpu in 1..8 {
                assert_eq!(allocator.owner(cpu), Some(probe.owner));
            }
        }
        let be = CpuAssignment {
            owner: 2,
            host_cpu_mask: 0b1000,
        };
        assert_eq!(
            allocator.install_boot_assignments(probe, [valid, be]),
            Ok(())
        );
    }

    #[test]
    fn cpu_lists_reject_ambiguous_or_out_of_range_placement() {
        assert_eq!(host_cpu_mask("1,3-5,63"), Ok(0b111010 | (1_u64 << 63)));
        assert_eq!(host_cpu_mask("0-63"), Ok(u64::MAX));
        for input in [
            "", "1,", ",1", "1,,2", "2-1", "1-2-3", "64", "0-64", "1,1", "1-3,2", " 1", "+1", "-1",
            "256",
        ] {
            assert_eq!(
                host_cpu_mask(input),
                Err(HostCpuAllocError::InvalidAssignment),
                "{input}"
            );
        }
    }

    #[test]
    fn out_of_range_release_does_not_free_a_valid_subset() {
        let allocator = HostCpuAllocator::<4>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let assignment = allocator.allocate(1, 2).unwrap();
        assert_eq!(
            allocator.release(CpuAssignment {
                host_cpu_mask: assignment.host_cpu_mask | (1 << 8),
                ..assignment
            }),
            Err(HostCpuAllocError::InvalidAssignment)
        );
        assert_eq!(allocator.owner(1), Some(1));
        assert_eq!(allocator.owner(2), Some(1));
    }

    #[test]
    fn reserves_sidecar_and_allocates_distinct_instances() {
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 1).unwrap();
        assert_eq!(allocator.owner(0), Some(OWNER_SIDECAR));
        assert_eq!(first.host_cpu_mask, 0b0110);
        assert_eq!(second.host_cpu_mask, 0b1000);
    }

    #[test]
    fn concurrent_allocations_never_assign_the_same_host_cpu() {
        let allocator = Arc::new(HostCpuAllocator::<8>::new());
        allocator.initialize(0xff, 0).unwrap();
        let mut threads = std::vec::Vec::new();
        for owner in 1..=7 {
            let allocator = Arc::clone(&allocator);
            threads.push(thread::spawn(move || allocator.allocate(owner, 1).unwrap()));
        }
        let mut assigned = 0_u64;
        for thread in threads {
            let assignment = thread.join().unwrap();
            assert_eq!(assignment.host_cpu_mask.count_ones(), 1);
            assert_eq!(assigned & assignment.host_cpu_mask, 0);
            assigned |= assignment.host_cpu_mask;
        }
        assert_eq!(assigned, 0xfe);
    }

    #[test]
    fn rolls_back_partial_allocation() {
        let allocator = HostCpuAllocator::<4>::new();
        allocator.initialize(0b0011, 0).unwrap();
        assert_eq!(
            allocator.allocate(1, 2),
            Err(HostCpuAllocError::InsufficientCpus)
        );
        assert_eq!(allocator.allocate(2, 1).unwrap().host_cpu_mask, 0b0010);
    }

    #[test]
    fn rejects_cross_instance_release() {
        let allocator = HostCpuAllocator::<4>::new();
        allocator.initialize(ONLINE_FOUR, 0).unwrap();
        let assignment = allocator.allocate(1, 2).unwrap();
        assert_eq!(
            allocator.release(CpuAssignment {
                owner: 2,
                host_cpu_mask: assignment.host_cpu_mask,
            }),
            Err(HostCpuAllocError::InvalidAssignment)
        );
        assert_eq!(allocator.release(assignment), Ok(()));
    }

    #[test]
    fn validates_online_and_sidecar_masks() {
        let allocator = HostCpuAllocator::<4>::new();
        assert_eq!(
            allocator.initialize(1 << 6, 0),
            Err(HostCpuAllocError::InvalidOnlineMask)
        );
        assert_eq!(
            allocator.initialize(ONLINE_FOUR, 4),
            Err(HostCpuAllocError::InvalidSidecar)
        );
    }

    #[test]
    fn notification_routes_are_instance_local_and_exclude_sidecar() {
        let allocator = HostCpuAllocator::<8>::new();
        allocator.initialize(0b10101101, 0).unwrap();
        let first = allocator.allocate(1, 2).unwrap();
        let second = allocator.allocate(2, 2).unwrap();
        assert_eq!(
            first.notification_targets::<8>().unwrap(),
            [
                2,
                3,
                UNASSIGNED_HOST_CPU,
                UNASSIGNED_HOST_CPU,
                UNASSIGNED_HOST_CPU,
                UNASSIGNED_HOST_CPU,
                UNASSIGNED_HOST_CPU,
                UNASSIGNED_HOST_CPU
            ]
        );
        assert_eq!(&second.notification_targets::<8>().unwrap()[..2], &[5, 7]);
        assert_eq!(
            CpuAssignment {
                owner: 1,
                host_cpu_mask: 1 << 8
            }
            .notification_targets::<8>(),
            Err(HostCpuAllocError::InvalidAssignment)
        );
    }
}
