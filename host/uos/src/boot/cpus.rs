//! One-time CPU bring-up and deployment binding, BSP setup and parked readiness.
use crate::MAX_CPUS;
use crate::boot::cpu_assignment::{CpuAssignment, HostCpuAllocator};
use crate::boot::mailbox::{CONTROL_CPU_READY, ControlMailbox, ControlRequest};

struct BootCpus {
    allocator: HostCpuAllocator<MAX_CPUS>,
    mailbox: ControlMailbox<MAX_CPUS>,
}
static CPUS: BootCpus = BootCpus {
    allocator: HostCpuAllocator::new(),
    mailbox: ControlMailbox::new(),
};
const BRINGUP_GFLUX_ID: u32 = 1;

pub fn initialize_host_cpu_pool(online: u64, sidecar: u8) -> CpuAssignment {
    CPUS.allocator
        .initialize(online, sidecar)
        .expect("invalid boot host CPU topology");
    let bringup_cpu_count = online.count_ones() as u8 - 1;
    if bringup_cpu_count == 0 {
        return CpuAssignment {
            owner: BRINGUP_GFLUX_ID,
            host_cpu_mask: 0,
        };
    }
    CPUS.allocator
        .allocate(BRINGUP_GFLUX_ID, bringup_cpu_count)
        .expect("failed to assign bring-up guest CPUs")
}

pub fn submit_cpu_ready(host_cpu: u8, instance: u32) -> bool {
    CPUS.mailbox
        .push(ControlRequest {
            opcode: CONTROL_CPU_READY,
            instance,
            host_cpu: u32::from(host_cpu),
            reserved: 0,
        })
        .is_ok()
}

/// Wait for every AP in the assignment to report its parked context ready.
pub fn wait_for_cpu_ready(cpu_mask: u64) {
    let mut ready = 0_u64;
    // An AP comes online before it registers its parked notification handler.
    while ready != cpu_mask {
        let Ok(request) = CPUS.mailbox.pop() else {
            core::hint::spin_loop();
            continue;
        };
        if request.opcode != CONTROL_CPU_READY
            || request.instance != BRINGUP_GFLUX_ID
            || request.host_cpu >= u64::BITS
        {
            panic!("invalid boot control request");
        }
        let bit = 1_u64 << request.host_cpu;
        if cpu_mask & bit == 0 || ready & bit != 0 {
            panic!("cpu-ready request violates active assignment");
        }
        ready |= bit;
    }
}

/// All bring-up CPUs have reported parked-context readiness and stay in boot idle.
pub fn install_instances(mask: u64, assignments: &[CpuAssignment], shared: bool) {
    let probe = CpuAssignment {
        owner: BRINGUP_GFLUX_ID,
        host_cpu_mask: mask,
    };
    CPUS.allocator
        .install_slice(probe, assignments, shared)
        .expect("invalid instance CPU placement");
}
