//! One-time CPU bring-up and deployment binding, not a runtime service.
use crate::MAX_CPUS;
use gflux_r0::cpu_alloc::{R0CpuAllocator, R0CpuLease};
use gflux_r0::mailbox::{CONTROL_CPU_READY, ControlMailbox, ControlRequest};

static R0_CPU_ALLOCATOR: R0CpuAllocator<MAX_CPUS> = R0CpuAllocator::new();
static CONTROL_MAILBOX: ControlMailbox<MAX_CPUS> = ControlMailbox::new();
const BRINGUP_GFLUX_ID: u32 = 1;

pub fn initialize_r0cpu_pool(online: u64, sidecar: u8) -> R0CpuLease {
    R0_CPU_ALLOCATOR
        .initialize(online, sidecar)
        .expect("invalid boot R0 CPU topology");
    let worker_count = online.count_ones() as u8 - 1;
    if worker_count == 0 {
        return R0CpuLease {
            owner: BRINGUP_GFLUX_ID,
            r0cpu_mask: 0,
        };
    }
    R0_CPU_ALLOCATOR
        .allocate(BRINGUP_GFLUX_ID, worker_count)
        .expect("failed to assign bring-up R3 CPUs")
}

pub fn submit_cpu_ready(r0cpu: u8, instance: u32) -> bool {
    CONTROL_MAILBOX
        .push(ControlRequest {
            opcode: CONTROL_CPU_READY,
            instance,
            r0cpu: u32::from(r0cpu),
            reserved: 0,
        })
        .is_ok()
}

pub fn verify_cpu_mailbox(cpu_mask: u64) -> u64 {
    let mut ready = 0_u64;
    while let Ok(request) = CONTROL_MAILBOX.pop() {
        if request.opcode != CONTROL_CPU_READY
            || request.instance != BRINGUP_GFLUX_ID
            || request.r0cpu >= u64::BITS
        {
            panic!("invalid boot control request");
        }
        let bit = 1_u64 << request.r0cpu;
        if cpu_mask & bit == 0 || ready & bit != 0 {
            panic!("cpu-ready request violates active lease");
        }
        ready |= bit;
    }
    assert_eq!(ready, cpu_mask);
    ready
}

/// All workers have finished their probes and are still in boot idle.
pub fn install_instances<const COUNT: usize>(mask: u64, leases: [R0CpuLease; COUNT], shared: bool) {
    let probe = R0CpuLease {
        owner: BRINGUP_GFLUX_ID,
        r0cpu_mask: mask,
    };
    let result = if shared {
        R0_CPU_ALLOCATOR.install_resident_leases(probe, leases)
    } else {
        R0_CPU_ALLOCATOR.install_boot_leases(probe, leases)
    };
    result.expect("invalid instance boot CPU placement");
}
