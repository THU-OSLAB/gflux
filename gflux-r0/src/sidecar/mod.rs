//! The pinned sidecar combines clock polling with nonblocking console output.
pub(crate) mod deadline;
pub(crate) mod timer;
use crate::cpu::{irq, lapic::LocalApic};

/// The pinned sidecar only supplies synthetic clock events. Core ownership,
/// packet arrival and runtime handoffs never pass through this loop.
pub fn run() -> ! {
    let poll_ticks = timer::poll_ticks();
    if poll_ticks != 0 {
        let mut next = crate::cpu::tsc();
        let runtime = crate::instance::runtime().expect("clock started before deployment");
        let mut console = crate::io::console::Drain::new(runtime.outputs());
        let timer = timer::Clock::new(
            runtime.timers(),
            if runtime.has_shared_image() {
                0
            } else {
                runtime.worker_mask()
            },
        );
        irq::enable();
        loop {
            let now = crate::cpu::tsc();
            if now >= next {
                LocalApic::current().send_ipi_mask(timer.poll(now), crate::abi::NOTIFY_VECTOR);
                next = now.saturating_add(poll_ticks);
            }
            console.poll();
            core::hint::spin_loop();
        }
    }
    loop {
        irq::enable_and_halt();
    }
}
