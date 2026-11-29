//! Per-vCPU LAPIC interrupts deliver clock events to locally bound guest CPUs.
use crate::cpu::lapic::LocalApic;
use crate::sync::once::OnceValue;
use core::arch::asm;

pub(crate) const VECTOR: u8 = 0xf0;
const TIMER_PERIODIC_COUNT: u32 = 10_000_000;
const SERVICE_HZ: u64 = 20_000;
const PIC_MASTER_DATA_PORT: u16 = 0x21;
const PIC_SLAVE_DATA_PORT: u16 = 0xa1;
const PIC_MASK_ALL_IRQS: u8 = 0xff;

static LAPIC_PERIOD: OnceValue<u32> = OnceValue::new();

pub fn initialize() {
    mask_legacy_pic();
    let lapic = LocalApic::current();
    let hz = crate::cpu::tsc_hz();
    lapic.configure_one_shot_timer(VECTOR, u32::MAX);
    let start = rdtsc();
    let initial = lapic.timer_count();
    while rdtsc().wrapping_sub(start) < hz / 1000 {
        core::hint::spin_loop();
    }
    let elapsed = rdtsc().wrapping_sub(start);
    let counts = initial - lapic.timer_count();
    let period = u64::from(counts) * hz / elapsed / SERVICE_HZ;
    assert!(period > 0 && LAPIC_PERIOD.publish(period as u32).is_ok());
    lapic.configure_periodic_timer(VECTOR, TIMER_PERIODIC_COUNT);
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
    let lapic = LocalApic::current();
    let cpu = crate::cpu::smp::local_state().id();
    let now = rdtsc();
    let mut notify = crate::sched::boot_endpoint().poll_timer(now);
    for resident in crate::sched::local_entries() {
        notify |= resident.state.poll_timer(now);
    }
    lapic.eoi();
    if notify {
        lapic.send_ipi(cpu as u8, crate::entry::NOTIFY_VECTOR);
    }
}

/// Start the virtual LAPIC clock on the worker registering its guest clock event.
pub fn start_local() {
    let period = *LAPIC_PERIOD.get().expect("LAPIC timer calibration");
    LocalApic::current().configure_periodic_timer(VECTOR, period);
}
