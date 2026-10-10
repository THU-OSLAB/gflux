//! BSP-only, opt-in cold-boot stage timestamps. No allocation or early GS use.
use core::arch::asm;
use core::cell::UnsafeCell;

const CAPACITY: usize = 128;
#[derive(Clone, Copy)]
struct Event {
    name: &'static str,
    tsc: u64,
}
struct Events(UnsafeCell<([Event; CAPACITY], usize)>);
// Only the BSP appends and dumps before it enters the sidecar loop. APs and
// IRQ handlers never access this boot-only record.
unsafe impl Sync for Events {}
static EVENTS: Events = Events(UnsafeCell::new(([Event { name: "", tsc: 0 }; CAPACITY], 0)));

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
    let (events, count) = unsafe { &mut *EVENTS.0.get() };
    assert!(*count < CAPACITY, "boot-profile event capacity exceeded");
    events[*count] = Event { name, tsc };
    *count += 1;
}

pub fn dump() {
    mark("profile.dump.begin");
    // SAFETY: the BSP is the only reader/writer during its boot sequence.
    let (events, count) = unsafe { &*EVENTS.0.get() };
    crate::println!("BOOT_R0 hz={} events={}", crate::cpu::tsc_hz(), count);
    for event in &events[..*count] {
        crate::println!("BOOT_R0 phase={} tsc={}", event.name, event.tsc);
    }
    crate::println!("BOOT_R0 phase=profile.dump.end tsc={}", cycles());
}
