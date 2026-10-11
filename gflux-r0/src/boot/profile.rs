//! BSP-only, opt-in cold-boot stage timestamps. No allocation or early GS use.
use core::arch::asm;
use core::cell::UnsafeCell;

const CAPACITY: usize = 128;
#[derive(Clone, Copy)]
struct Event {
    name: &'static str,
    tsc: u64,
}

struct Recording {
    events: [Event; CAPACITY],
    count: usize,
    dropped: usize,
}

struct Events(UnsafeCell<Recording>);
// Only the BSP appends and dumps before it enters the sidecar loop. APs and
// IRQ handlers never access this boot-only record.
unsafe impl Sync for Events {}
static EVENTS: Events = Events(UnsafeCell::new(Recording {
    events: [Event { name: "", tsc: 0 }; CAPACITY],
    count: 0,
    dropped: 0,
}));

#[inline]
fn cycles() -> u64 {
    let lo: u32;
    let hi: u32;
    unsafe {
        asm!("lfence; rdtsc; lfence", out("eax") lo, out("edx") hi, options(nostack, preserves_flags));
    }
    (u64::from(hi) << 32) | u64::from(lo)
}

pub fn mark(name: &'static str) {
    let tsc = cycles();
    // SAFETY: BSP-only boot callers; no IRQ or AP calls this module.
    let recording = unsafe { &mut *EVENTS.0.get() };
    if recording.count == CAPACITY {
        recording.dropped += 1;
        return;
    }
    recording.events[recording.count] = Event { name, tsc };
    recording.count += 1;
}

/// Correlate prepared-instance activation with the R3 clock. Construction is
/// reported separately so preallocation cannot disappear from startup results.
pub fn instance(owner: u64, phase: &'static str) {
    let tsc = cycles();
    crate::println!("BOOT_R0 instance={} phase={} tsc={}", owner, phase, tsc);
}

pub fn dump() {
    mark("profile.dump.begin");
    // SAFETY: the BSP is the only reader/writer during its boot sequence.
    let recording = unsafe { &*EVENTS.0.get() };
    crate::println!(
        "BOOT_R0 hz={} events={} dropped={}",
        crate::cpu::tsc_hz(),
        recording.count,
        recording.dropped
    );
    for event in &recording.events[..recording.count] {
        crate::println!("BOOT_R0 phase={} tsc={}", event.name, event.tsc);
    }
    crate::println!("BOOT_R0 phase=profile.dump.end tsc={}", cycles());
}
