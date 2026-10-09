//! One-time CPU bring-up and deployment binding, not a runtime service.
use crate::MAX_CPUS;
use gflux_r0::core_alloc::{CoreAllocator, CoreLease};
use gflux_r0::mailbox::{CONTROL_CPU_READY, ControlMailbox, ControlRequest};

static CORE_ALLOCATOR: CoreAllocator<MAX_CPUS> = CoreAllocator::new();
static CONTROL_MAILBOX: ControlMailbox<MAX_CPUS> = ControlMailbox::new();
const BRINGUP_GFLUX_ID: u32 = 1;

pub fn initialize_core_pool(online: u64, sidecar: u8) -> CoreLease {
    CORE_ALLOCATOR
        .initialize(online, sidecar)
        .expect("invalid boot core topology");
    let r3_cpus = online.count_ones() as u8 - 1;
    if r3_cpus == 0 {
        return CoreLease {
            owner: BRINGUP_GFLUX_ID,
            cores: 0,
        };
    }
    CORE_ALLOCATOR
        .allocate(BRINGUP_GFLUX_ID, r3_cpus)
        .expect("failed to assign bring-up R3 CPUs")
}

pub fn submit_cpu_ready(vcpu: u8, instance: u32) -> bool {
    CONTROL_MAILBOX
        .push(ControlRequest {
            opcode: CONTROL_CPU_READY,
            instance,
            vcpu: u32::from(vcpu),
            reserved: 0,
        })
        .is_ok()
}

pub fn verify_cpu_mailbox(cpu_mask: u64) -> u64 {
    let mut ready = 0_u64;
    while let Ok(request) = CONTROL_MAILBOX.pop() {
        if request.opcode != CONTROL_CPU_READY
            || request.instance != BRINGUP_GFLUX_ID
            || request.vcpu >= u64::BITS
        {
            panic!("invalid boot control request");
        }
        let bit = 1_u64 << request.vcpu;
        if cpu_mask & bit == 0 || ready & bit != 0 {
            panic!("cpu-ready request violates active lease");
        }
        ready |= bit;
    }
    assert_eq!(ready, cpu_mask);
    ready
}

/// All workers have finished their probes and are still in boot idle.
pub fn install_instances<const COUNT: usize>(mask: u64, leases: [CoreLease; COUNT], shared: bool) {
    let probe = CoreLease {
        owner: BRINGUP_GFLUX_ID,
        cores: mask,
    };
    let result = if shared {
        CORE_ALLOCATOR.install_resident_leases(probe, leases)
    } else {
        CORE_ALLOCATOR.install_boot_leases(probe, leases)
    };
    result.expect("invalid instance boot CPU placement");
}
