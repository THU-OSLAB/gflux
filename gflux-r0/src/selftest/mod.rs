//! Bootstrap correctness checks and freestanding CPL3 fixtures.
//!
//! The worker payload is also the initial parked context before Linux handoff;
//! it cannot simply be compiled out independently of that boot protocol.
//! White-box SMP/TLB checks are children of their runtime owners, but their
//! implementations live here rather than exposing private runtime state.

use core::arch::global_asm;
use gflux_r0::notify::SoftUintr;

use crate::smp::selftest as smp;
#[cfg(feature = "ipi-bench")]
pub(crate) use smp::direct_ipi_peers;

global_asm!(include_str!("user.S"),
    ipi_bench = const cfg!(feature = "ipi-bench") as u8,
    options(att_syntax));
global_asm!(include_str!("notification.S"), options(att_syntax));

pub(crate) fn early() {
    let notify = SoftUintr::new();
    let posted = notify.notify(1 << 5);
    let requested = notify.enable();
    let claimed = notify.try_claim();
    let pending = notify.complete(false);
    assert!(posted && requested && claimed == Some(5) && !pending);
    crate::println!("[gflux-r0] software-UINTR state machine ready");
    let caps = crate::tlb::selftest::run();
    crate::println!(
        "[gflux-r0] address-space switch passed: pcid={} invpcid={}",
        caps.pcid,
        caps.invpcid
    );
}

/// Preserve the bootstrap handshake order: workers must finish IRQ masking
/// checks before the direct benchmark, and cannot enter Linux during tests.
pub(crate) fn workers(online: u8, bsp: u8, worker_mask: u64) {
    smp::local_tlb_fence_self_test();
    smp::tlb_shootdown_self_test(online, bsp);
    smp::page_fault_self_test(online, bsp);
    smp::irq_enable_self_test(online, bsp);
    smp::notification_send_self_test(worker_mask);
    #[cfg(feature = "ipi-bench")]
    crate::perf::ipi::run(worker_mask);
    smp::cooperative_tlb_self_test(online, bsp);
    smp::mpk_return_self_test(online, bsp);
    smp::ipi_self_test(online, bsp);
    smp::pending_notification_self_test(online, bsp);
}
