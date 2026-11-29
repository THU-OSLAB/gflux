//! Drain buffered guest console output from the boot CPU.
pub fn run() -> ! {
    if let Some(runtime) = crate::instance::runtime() {
        let mut console = crate::io::console::Drain::new(runtime.outputs());
        crate::cpu::irq::enable();
        loop {
            console.poll();
            core::hint::spin_loop();
        }
    }
    loop {
        crate::cpu::irq::enable_and_halt();
    }
}
