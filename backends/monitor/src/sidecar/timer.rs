//! LAPIC bootstrap timer and R3 deadline polling.
use core::arch::asm;
use core::sync::atomic::{AtomicU64, Ordering};

use crate::cpu::irq;
use crate::cpu::lapic::LocalApic;

pub(crate) const VECTOR: u8 = 0xf0;
const TIMER_PERIODIC_COUNT: u32 = 10_000_000;
const TIMER_POLL_HZ: u64 = 500_000;
const PIC_MASTER_DATA_PORT: u16 = 0x21;
const PIC_SLAVE_DATA_PORT: u16 = 0xa1;
const PIC_MASK_ALL_IRQS: u8 = 0xff;

struct TimerState {
    ticks: AtomicU64,
    poll_ticks: crate::sync::OnceValue<u64>,
}
static TIMER: TimerState = TimerState {
    ticks: AtomicU64::new(0),
    poll_ticks: crate::sync::OnceValue::new(),
};

pub fn initialize() -> u64 {
    mask_legacy_pic();
    let lapic = LocalApic::current();
    let observed = self_test(&lapic);
    lapic.configure_periodic_timer(VECTOR, TIMER_PERIODIC_COUNT);
    observed
}

fn self_test(lapic: &LocalApic) -> u64 {
    const SELF_TEST_COUNT: u32 = 1_000;
    const SELF_TEST_TIMEOUT_CYCLES: u64 = 50_000_000;
    let before = TIMER.ticks.load(Ordering::Acquire);
    lapic.configure_one_shot_timer(VECTOR, SELF_TEST_COUNT);
    // Keep TCG from hanging indefinitely if its LAPIC timer model is absent or
    // too slow. KVM must observe the hardware-backed tick within this budget.
    let deadline = rdtsc().wrapping_add(SELF_TEST_TIMEOUT_CYCLES);
    irq::enable();
    while TIMER.ticks.load(Ordering::Acquire) == before && rdtsc() < deadline {
        core::hint::spin_loop();
    }
    irq::disable();
    TIMER.ticks.load(Ordering::Acquire)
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
    TIMER.ticks.fetch_add(1, Ordering::Release);
    LocalApic::current().eoi();
}

pub fn enable_linux_timers(tsc_hz: u64) {
    crate::io::serial::buffer_runtime_output();
    assert!(
        TIMER
            .poll_ticks
            .publish((tsc_hz / TIMER_POLL_HZ).max(1))
            .is_ok(),
        "timer poll interval already published"
    );
}

pub(crate) fn poll_ticks() -> u64 {
    TIMER.poll_ticks.get().copied().unwrap_or(0)
}

pub(crate) struct Clock {
    endpoints: &'static [&'static crate::instance::cpu::Endpoint],
    boot_endpoints: [Option<&'static crate::instance::cpu::Endpoint>; crate::MAX_CPUS],
}

impl Clock {
    pub(crate) fn new(
        endpoints: &'static [&'static crate::instance::cpu::Endpoint],
        boot_workers: u64,
    ) -> Self {
        let boot_endpoints = core::array::from_fn(|worker| {
            (boot_workers & (1 << worker) != 0).then(|| crate::cpu::smp::boot_endpoint(worker))
        });
        Self {
            endpoints,
            boot_endpoints,
        }
    }

    pub(crate) fn poll(&self, now: u64) -> u64 {
        self.endpoints
            .iter()
            .copied()
            .chain(self.boot_endpoints.iter().copied().flatten())
            .filter(|endpoint| endpoint.poll_timer(now))
            .fold(0, |mask, endpoint| mask | (1 << endpoint.id()))
    }
}
