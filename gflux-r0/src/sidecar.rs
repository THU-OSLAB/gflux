//! Synthetic guest clock service; no CPU or network scheduling.
use core::arch::asm;
use core::sync::atomic::{AtomicU64, Ordering};

use crate::irq;
use crate::lapic::LocalApic;

pub const TIMER_VECTOR: u8 = 0xf0;
const TIMER_SELF_TEST_COUNT: u32 = 1_000;
const TIMER_PERIODIC_COUNT: u32 = 10_000_000;
const TIMER_SELF_TEST_TIMEOUT_CYCLES: u64 = 50_000_000;
const TIMER_POLL_HZ: u64 = 500_000;
const PIC_MASTER_DATA_PORT: u16 = 0x21;
const PIC_SLAVE_DATA_PORT: u16 = 0xa1;
const PIC_MASK_ALL_IRQS: u8 = 0xff;

static TIMER_TICKS: AtomicU64 = AtomicU64::new(0);
static LINUX_TIMER_POLL_TICKS: AtomicU64 = AtomicU64::new(0);

pub fn initialize() -> u64 {
    mask_legacy_pic();
    let before = TIMER_TICKS.load(Ordering::Acquire);
    let lapic = LocalApic::current();
    lapic.configure_one_shot_timer(TIMER_VECTOR, TIMER_SELF_TEST_COUNT);

    // Keep TCG from hanging indefinitely if its LAPIC timer model is absent or
    // too slow. KVM must observe the hardware-backed tick within this budget.
    let deadline = rdtsc().wrapping_add(TIMER_SELF_TEST_TIMEOUT_CYCLES);
    irq::enable();
    while TIMER_TICKS.load(Ordering::Acquire) == before && rdtsc() < deadline {
        core::hint::spin_loop();
    }
    irq::disable();
    let observed = TIMER_TICKS.load(Ordering::Acquire);
    lapic.configure_periodic_timer(TIMER_VECTOR, TIMER_PERIODIC_COUNT);
    observed
}

fn mask_legacy_pic() {
    // SeaBIOS leaves the 8259 PIC active. Once IF is set, its IRQ0 would use
    // vector 8 and collide with x86 #DF, so r0 masks both PICs before APIC mode.
    unsafe {
        asm!(
            "out dx, al",
            in("dx") PIC_MASTER_DATA_PORT,
            in("al") PIC_MASK_ALL_IRQS,
            options(nomem, nostack, preserves_flags)
        );
        asm!(
            "out dx, al",
            in("dx") PIC_SLAVE_DATA_PORT,
            in("al") PIC_MASK_ALL_IRQS,
            options(nomem, nostack, preserves_flags)
        );
    }
}

fn rdtsc() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "lfence",
            "rdtsc",
            out("eax") low,
            out("edx") high,
            options(nomem, nostack)
        );
    }
    (u64::from(high) << u32::BITS) | u64::from(low)
}

pub fn handle_timer_interrupt() {
    TIMER_TICKS.fetch_add(1, Ordering::Release);
    LocalApic::current().eoi();
}

/// The pinned sidecar only supplies synthetic clock events. Core ownership,
/// packet arrival and runtime handoffs never pass through this loop.
pub fn run() -> ! {
    let poll_ticks = LINUX_TIMER_POLL_TICKS.load(Ordering::Acquire);
    if poll_ticks != 0 {
        let mut next = rdtsc();
        let mut console = crate::console::Drain::new();
        irq::enable();
        loop {
            let now = rdtsc();
            if now >= next {
                crate::smp::poll_linux_timers(now);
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

pub fn enable_linux_timers(tsc_hz: u64) {
    crate::serial::buffer_runtime_output();
    LINUX_TIMER_POLL_TICKS.store((tsc_hz / TIMER_POLL_HZ).max(1), Ordering::Release);
}
