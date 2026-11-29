//! Serialized timestamps in invariant TSC ticks for scheduling.
use core::arch::asm;

pub(crate) fn rdtsc_begin() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "lfence",
            "rdtsc",
            out("eax") low,
            out("edx") high,
            options(nomem, nostack)
        )
    };
    (u64::from(high) << 32) | u64::from(low)
}
