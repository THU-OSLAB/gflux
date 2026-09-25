//! Isolated x2APIC ring0-to-ring0 baseline, before any Linux/sidecar timers.
//! One request in flight; no retransmission. Coordination is outside t0..t1.
//! All timestamps are invariant-TSC ticks, not frequency-scaled core cycles.

use core::arch::{asm, global_asm};
use core::cell::UnsafeCell;
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};

pub const VECTOR: u8 = 0xe0;
const WARMUP: usize = 64;
const SAMPLES: usize = 1024;
const ROUNDS: usize = WARMUP + SAMPLES;
const _: () = assert!(
    VECTOR >= gflux_r0::device_irq::HARD_VECTOR + gflux_r0::device_irq::SLOTS as u8
        && VECTOR < 0xef
);

#[repr(C, align(64))]
struct Receiver {
    entry: AtomicU64,
    exit: AtomicU64,
    count: AtomicU64,
}

// Written by the receiver's IRQ assembly only. Both CPUs read aligned words;
// ACK's release/acquire publishes the complete record after IRETQ.
#[unsafe(no_mangle)]
static GFLUX_RAW_RECEIVER: Receiver = Receiver {
    entry: AtomicU64::new(0),
    exit: AtomicU64::new(0),
    count: AtomicU64::new(0),
};

#[repr(align(64))]
struct Line<T>(T);
static ACK: Line<AtomicU64> = Line(AtomicU64::new(0));
static RESUMED: Line<AtomicU64> = Line(AtomicU64::new(0));
static READY: Line<AtomicBool> = Line(AtomicBool::new(false));
static DONE: Line<AtomicBool> = Line(AtomicBool::new(false));
static PHASE: Line<AtomicUsize> = Line(AtomicUsize::new(0));
static SENDER: AtomicUsize = AtomicUsize::new(usize::MAX);
static RECEIVER: AtomicUsize = AtomicUsize::new(usize::MAX);

#[derive(Clone, Copy)]
struct Sample {
    begin: u64,
    sent: u64,
    entry: u64,
    exit: u64,
    resumed: u64,
    observed: u64,
}
const EMPTY: Sample = Sample {
    begin: 0,
    sent: 0,
    entry: 0,
    exit: 0,
    resumed: 0,
    observed: 0,
};
struct Results(UnsafeCell<[Sample; ROUNDS]>);
// Exactly one sender owns mutation, then DONE release hands immutable access
// to the BSP. No other code gets a reference and the benchmark runs once.
unsafe impl Sync for Results {}
static RESULTS: Results = Results(UnsafeCell::new([EMPTY; ROUNDS]));

global_asm!(include_str!("raw_ipi_entry.S"),
    entry = const core::mem::offset_of!(Receiver, entry),
    exit = const core::mem::offset_of!(Receiver, exit),
    count = const core::mem::offset_of!(Receiver, count),
    options(att_syntax));
unsafe extern "C" {
    fn gflux_raw_ipi_entry();
}
pub fn entry_address() -> usize {
    gflux_raw_ipi_entry as *const () as usize
}

#[inline(always)]
fn stamp() -> u64 {
    let lo: u32;
    let hi: u32;
    unsafe {
        asm!("lfence", "rdtsc", "lfence", out("eax") lo, out("edx") hi,
                  options(nostack, preserves_flags));
    }
    (u64::from(hi) << 32) | u64::from(lo)
}

/// Includes the production publication fences; t0 precedes MFENCE/LFENCE and
/// t1 follows WRMSR. Register preparation and both stamp fences are measured.
#[inline(always)]
fn send(destination: u32) -> (u64, u64) {
    let begin: u64;
    let finish: u64;
    unsafe {
        asm!(
            "lfence", "rdtsc", "lfence", "shl rdx, 32", "or rax, rdx",
            "mov {begin}, rax",
            "mov ecx, 0x830", "mov eax, {vector:e}", "mov edx, {destination:e}",
            "mfence", "lfence", "wrmsr",
            "lfence", "rdtsc", "lfence", "shl rdx, 32", "or rax, rdx",
            "mov {finish}, rax",
            begin = out(reg) begin, finish = out(reg) finish,
            vector = in(reg) u32::from(VECTOR), destination = in(reg) destination,
            out("rax") _, out("rcx") _, out("rdx") _, options(nostack)
        );
    }
    (begin, finish)
}

fn wait(mut ready: impl FnMut() -> bool) {
    let deadline = crate::cpu::tsc() + 5 * crate::cpu::tsc_hz();
    while !ready() {
        assert!(crate::cpu::tsc() < deadline, "raw IPI handshake timed out");
        core::hint::spin_loop();
    }
}

/// Called by APs before their first CPL3 transition, with hardware IF clear.
pub fn park(cpu: usize) {
    wait(|| PHASE.0.load(Ordering::Acquire) != 0);
    if cpu == SENDER.load(Ordering::Relaxed) {
        wait(|| READY.0.load(Ordering::Acquire));
        let destination = RECEIVER.load(Ordering::Relaxed) as u32;
        for index in 0..ROUNDS {
            let (begin, sent) = send(destination);
            wait(|| ACK.0.load(Ordering::Acquire) == index as u64 + 1);
            let observed = stamp();
            let sample = Sample {
                begin,
                sent,
                observed,
                entry: GFLUX_RAW_RECEIVER.entry.load(Ordering::Relaxed),
                exit: GFLUX_RAW_RECEIVER.exit.load(Ordering::Relaxed),
                resumed: RESUMED.0.load(Ordering::Relaxed),
            };
            unsafe {
                (*RESULTS.0.get())[index] = sample;
            }
        }
        DONE.0.store(true, Ordering::Release);
    } else if cpu == RECEIVER.load(Ordering::Relaxed) {
        crate::irq::enable();
        READY.0.store(true, Ordering::Release);
        for sequence in 1..=ROUNDS as u64 {
            wait(|| GFLUX_RAW_RECEIVER.count.load(Ordering::Acquire) == sequence);
            RESUMED.0.store(stamp(), Ordering::Relaxed);
            ACK.0.store(sequence, Ordering::Release);
        }
        crate::irq::disable();
    }
    wait(|| PHASE.0.load(Ordering::Acquire) == 2);
}

pub fn run(online: u64, bsp: u8) {
    assert!(
        crate::lapic::LocalApic::current().is_x2apic(),
        "raw IPI needs x2APIC"
    );
    let workers = online & !(1 << bsp);
    assert!(
        workers.count_ones() >= 2,
        "raw IPI needs two distinct workers"
    );
    let sender = workers.trailing_zeros() as usize;
    let receiver = (workers & !(1 << sender)).trailing_zeros() as usize;
    SENDER.store(sender, Ordering::Relaxed);
    RECEIVER.store(receiver, Ordering::Relaxed);
    PHASE.0.store(1, Ordering::Release);
    wait(|| DONE.0.load(Ordering::Acquire));
    let samples = unsafe { &*RESULTS.0.get() };
    for sample in &samples[WARMUP..] {
        assert!(
            sample.begin <= sample.sent
                && sample.begin <= sample.entry
                && sample.entry <= sample.exit
                && sample.exit <= sample.resumed
                && sample.resumed <= sample.observed,
            "raw IPI TSC ordering"
        );
    }
    for (label, delta) in [
        (
            "icr-call",
            (|s: &Sample| s.sent - s.begin) as fn(&Sample) -> u64,
        ),
        ("send-to-entry", |s: &Sample| s.entry - s.begin),
        ("entry-to-eoi-stamp", |s: &Sample| s.exit - s.entry),
        ("eoi-stamp-to-resume", |s: &Sample| s.resumed - s.exit),
        ("send-to-resume", |s: &Sample| s.resumed - s.begin),
        ("sender-observed", |s: &Sample| s.observed - s.begin),
    ] {
        let mut values = [0_u64; SAMPLES];
        for (value, sample) in values.iter_mut().zip(&samples[WARMUP..]) {
            *value = delta(sample);
        }
        values.sort_unstable();
        crate::println!(
            "[gflux-r0] raw IPI: stage={} samples={} min={} median={} p95={} max={} tsc_ticks",
            label,
            SAMPLES,
            values[0],
            values[SAMPLES / 2],
            values[(SAMPLES - 1) * 95 / 100],
            values[SAMPLES - 1]
        );
    }
    crate::println!(
        "[gflux-r0] raw IPI benchmark passed: sender={} receiver={} warmup={} samples={} tsc_hz={} ring0=1 x2apic=1",
        sender,
        receiver,
        WARMUP,
        SAMPLES,
        crate::cpu::tsc_hz()
    );
    PHASE.0.store(2, Ordering::Release);
}
