//! Direct CPL3 sender -> R0 IPI -> CPL3 receiver benchmark.
//! The C payload and these results exist only with `direct-ipi-bench`.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

const WARMUP: usize = 64;
const SAMPLES: usize = 1024;
const ROUNDS: usize = WARMUP + SAMPLES;
const TIMEOUT_SECONDS: u64 = 5;
static ACTIVE: AtomicBool = AtomicBool::new(false);

unsafe extern "C" {
    static gflux_direct_arm: AtomicU64;
    static gflux_direct_sender_logical: AtomicU64;
    static gflux_direct_receiver_logical: AtomicU64;
    static gflux_direct_receiver_cpu: AtomicU64;
    static gflux_direct_index: AtomicU64;
    static gflux_direct_done: AtomicU64;
    static gflux_direct_receiver_done: AtomicU64;
    static gflux_direct_error: AtomicU64;
    static gflux_direct_t0: [AtomicU64; ROUNDS];
    static gflux_direct_t1: [AtomicU64; ROUNDS];
    static gflux_direct_r0: [AtomicU64; ROUNDS];
    static gflux_direct_r0_exit: [AtomicU64; ROUNDS];
    static gflux_direct_t2: [AtomicU64; ROUNDS];
    static gflux_direct_t3: [AtomicU64; ROUNDS];
    static gflux_direct_t4: [AtomicU64; ROUNDS];
    static gflux_direct_empty: [AtomicU64; SAMPLES];
}

pub fn skip() {
    unsafe { gflux_direct_arm.store(2, Ordering::Release) };
    crate::println!("[gflux-r0] direct IPI benchmark skipped: needs two workers");
}

pub fn run(sender_logical: u64, receiver_logical: u64, receiver_cpu: usize) {
    unsafe {
        gflux_direct_sender_logical.store(sender_logical, Ordering::Relaxed);
        gflux_direct_receiver_logical.store(receiver_logical, Ordering::Relaxed);
        gflux_direct_receiver_cpu.store(receiver_cpu as u64, Ordering::Relaxed);
        ACTIVE.store(true, Ordering::Release);
        gflux_direct_arm.store(1, Ordering::Release);
    }
    let deadline =
        crate::cpu::tsc().saturating_add(crate::cpu::tsc_hz().saturating_mul(TIMEOUT_SECONDS));
    loop {
        let done = unsafe { gflux_direct_done.load(Ordering::Acquire) };
        let receiver_done = unsafe { gflux_direct_receiver_done.load(Ordering::Acquire) };
        let error = unsafe { gflux_direct_error.load(Ordering::Acquire) };
        assert_eq!(error, 0, "direct IPI benchmark CPL3 error");
        if done != 0 && receiver_done != 0 {
            break;
        }
        assert!(
            crate::cpu::tsc() < deadline,
            "direct IPI benchmark timed out"
        );
        core::hint::spin_loop();
    }
    ACTIVE.store(false, Ordering::Release);
    unsafe { gflux_direct_arm.store(2, Ordering::Release) };

    let (empty_min, empty_med, empty_p95, empty_max) = summarize_empty();
    crate::println!(
        "[gflux-r0] direct IPI: stage=empty-send-gate samples={} min={} median={} p95={} max={} cycles",
        SAMPLES,
        empty_min,
        empty_med,
        empty_p95,
        empty_max
    );
    unsafe {
        print_delta("sender-return", &gflux_direct_t0, &gflux_direct_t1);
        print_delta("send-to-r0-entry", &gflux_direct_t0, &gflux_direct_r0);
        print_signed_delta(
            "sender-return-to-r0-entry",
            &gflux_direct_t1,
            &gflux_direct_r0,
        );
        print_delta("r0-entry-to-c-end", &gflux_direct_r0, &gflux_direct_r0_exit);
        print_delta(
            "c-end-to-cpl3-dispatch",
            &gflux_direct_r0_exit,
            &gflux_direct_t2,
        );
        print_delta("r0-to-cpl3-dispatch", &gflux_direct_r0, &gflux_direct_t2);
        print_delta("send-to-cpl3-dispatch", &gflux_direct_t0, &gflux_direct_t2);
        print_delta(
            "cpl3-dispatch-to-return",
            &gflux_direct_t2,
            &gflux_direct_t3,
        );
        print_delta("send-to-observed", &gflux_direct_t0, &gflux_direct_t4);
    }
    crate::println!(
        "[gflux-r0] direct IPI benchmark passed: sender={} receiver={} warmup={} samples={} vector=6",
        sender_logical,
        receiver_logical,
        WARMUP,
        SAMPLES
    );
}

/// The timestamp is taken at the beginning of the R0 notification handler.
/// Only the selected receiver writes this array, and only while the CPL3
/// sender has one outstanding request.
#[inline(always)]
pub fn mark_r0_entry(cpu: usize, timestamp: u64) {
    if !ACTIVE.load(Ordering::Acquire)
        || unsafe { gflux_direct_arm.load(Ordering::Relaxed) } != 1
        || unsafe { gflux_direct_receiver_cpu.load(Ordering::Relaxed) } != cpu as u64
    {
        return;
    }
    let index = unsafe { gflux_direct_index.load(Ordering::Acquire) as usize };
    if index < ROUNDS {
        unsafe { gflux_direct_r0[index].store(timestamp, Ordering::Release) };
    }
}

/// Called after Rust interrupt-return validation and before the assembly
/// epilogue. The remaining interval includes probe store/return, GPR pops,
/// SWAPGS, IRETQ, and the CPL3 probe prologue; it is not IRETQ alone.
#[inline(always)]
pub fn mark_r0_exit(cpu: usize, timestamp: u64) {
    if !ACTIVE.load(Ordering::Acquire)
        || unsafe { gflux_direct_receiver_cpu.load(Ordering::Relaxed) } != cpu as u64
    {
        return;
    }
    let index = unsafe { gflux_direct_index.load(Ordering::Acquire) as usize };
    if index < ROUNDS {
        unsafe { gflux_direct_r0_exit[index].store(timestamp, Ordering::Release) };
    }
}

fn summarize_empty() -> (u64, u64, u64, u64) {
    let mut values = [0_u64; SAMPLES];
    for (index, value) in values.iter_mut().enumerate() {
        *value = unsafe { gflux_direct_empty[index].load(Ordering::Acquire) };
    }
    values.sort_unstable();
    (
        values[0],
        values[SAMPLES / 2],
        values[(SAMPLES - 1) * 95 / 100],
        values[SAMPLES - 1],
    )
}

fn print_delta(label: &str, start: &[AtomicU64; ROUNDS], end: &[AtomicU64; ROUNDS]) {
    let mut values = [0_u64; SAMPLES];
    for (sample, value) in values.iter_mut().enumerate() {
        let index = WARMUP + sample;
        let begin = start[index].load(Ordering::Acquire);
        let finish = end[index].load(Ordering::Acquire);
        assert!(
            begin != 0 && finish >= begin,
            "invalid direct IPI TSC order"
        );
        *value = finish - begin;
    }
    values.sort_unstable();
    crate::println!(
        "[gflux-r0] direct IPI: stage={} samples={} min={} median={} p95={} max={} cycles",
        label,
        SAMPLES,
        values[0],
        values[SAMPLES / 2],
        values[(SAMPLES - 1) * 95 / 100],
        values[SAMPLES - 1]
    );
}

fn print_signed_delta(label: &str, start: &[AtomicU64; ROUNDS], end: &[AtomicU64; ROUNDS]) {
    let mut values = [0_i64; SAMPLES];
    for (sample, value) in values.iter_mut().enumerate() {
        let index = WARMUP + sample;
        let begin = start[index].load(Ordering::Acquire);
        let finish = end[index].load(Ordering::Acquire);
        assert!(begin != 0 && finish != 0, "missing direct IPI TSC stamp");
        let delta = i128::from(finish) - i128::from(begin);
        *value = i64::try_from(delta).expect("direct IPI interval exceeds i64");
    }
    values.sort_unstable();
    crate::println!(
        "[gflux-r0] direct IPI: stage={} samples={} min={} median={} p95={} max={} cycles",
        label,
        SAMPLES,
        values[0],
        values[SAMPLES / 2],
        values[(SAMPLES - 1) * 95 / 100],
        values[SAMPLES - 1]
    );
}
