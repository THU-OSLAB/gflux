//! Direct CPL3 sender -> R0 IPI -> CPL3 receiver benchmark.
//! The C payload and these results exist only with `ipi-bench`.

use super::stats::summarize;

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

const WARMUP: usize = 64;
const SAMPLES: usize = 1024;
const ROUNDS: usize = WARMUP + SAMPLES;
const TIMEOUT_SECONDS: u64 = 5;
static ACTIVE: AtomicBool = AtomicBool::new(false);

unsafe extern "C" {
    static gflux_ipi_bench_arm: AtomicU64;
    static gflux_ipi_bench_sender_logical: AtomicU64;
    static gflux_ipi_bench_receiver_logical: AtomicU64;
    static gflux_ipi_bench_receiver_cpu: AtomicU64;
    static gflux_ipi_bench_index: AtomicU64;
    static gflux_ipi_bench_done: AtomicU64;
    static gflux_ipi_bench_receiver_done: AtomicU64;
    static gflux_ipi_bench_error: AtomicU64;
    static gflux_ipi_bench_t0: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_t1: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_r0: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_r0_exit: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_t2: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_t3: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_t4: [AtomicU64; ROUNDS];
    static gflux_ipi_bench_empty: [AtomicU64; SAMPLES];
}

fn skip() {
    unsafe { gflux_ipi_bench_arm.store(2, Ordering::Release) };
    crate::println!("[gflux-monitor] IPI benchmark skipped: needs two CPUs");
}

pub(crate) fn run(cpu_mask: u64) {
    let Some((sender_logical, receiver_logical, receiver_cpu)) =
        crate::boot::tests::direct_ipi_peers(cpu_mask)
    else {
        skip();
        return;
    };
    unsafe {
        gflux_ipi_bench_sender_logical.store(sender_logical, Ordering::Relaxed);
        gflux_ipi_bench_receiver_logical.store(receiver_logical, Ordering::Relaxed);
        gflux_ipi_bench_receiver_cpu.store(receiver_cpu as u64, Ordering::Relaxed);
        ACTIVE.store(true, Ordering::Release);
        gflux_ipi_bench_arm.store(1, Ordering::Release);
    }
    let deadline =
        crate::cpu::tsc().saturating_add(crate::cpu::tsc_hz().saturating_mul(TIMEOUT_SECONDS));
    loop {
        let done = unsafe { gflux_ipi_bench_done.load(Ordering::Acquire) };
        let receiver_done = unsafe { gflux_ipi_bench_receiver_done.load(Ordering::Acquire) };
        let error = unsafe { gflux_ipi_bench_error.load(Ordering::Acquire) };
        assert_eq!(error, 0, "IPI benchmark CPL3 error");
        if done != 0 && receiver_done != 0 {
            break;
        }
        assert!(crate::cpu::tsc() < deadline, "IPI benchmark timed out");
        core::hint::spin_loop();
    }
    ACTIVE.store(false, Ordering::Release);
    unsafe { gflux_ipi_bench_arm.store(2, Ordering::Release) };

    let (empty_min, empty_med, empty_p95, empty_max) = summarize_empty();
    crate::println!(
        "[gflux-monitor] IPI: stage=empty-send-gate samples={} min={} median={} p95={} max={} tsc_ticks",
        SAMPLES,
        empty_min,
        empty_med,
        empty_p95,
        empty_max
    );
    unsafe {
        print_delta("sender-return", &gflux_ipi_bench_t0, &gflux_ipi_bench_t1);
        print_delta("send-to-r0-entry", &gflux_ipi_bench_t0, &gflux_ipi_bench_r0);
        print_signed_delta(
            "sender-return-to-r0-entry",
            &gflux_ipi_bench_t1,
            &gflux_ipi_bench_r0,
        );
        print_delta(
            "r0-entry-to-c-end",
            &gflux_ipi_bench_r0,
            &gflux_ipi_bench_r0_exit,
        );
        print_delta(
            "c-end-to-cpl3-dispatch",
            &gflux_ipi_bench_r0_exit,
            &gflux_ipi_bench_t2,
        );
        print_delta(
            "r0-to-cpl3-dispatch",
            &gflux_ipi_bench_r0,
            &gflux_ipi_bench_t2,
        );
        print_delta(
            "send-to-cpl3-dispatch",
            &gflux_ipi_bench_t0,
            &gflux_ipi_bench_t2,
        );
        print_delta(
            "cpl3-dispatch-to-return",
            &gflux_ipi_bench_t2,
            &gflux_ipi_bench_t3,
        );
        print_delta("send-to-resume", &gflux_ipi_bench_t0, &gflux_ipi_bench_t3);
        print_delta("send-to-observed", &gflux_ipi_bench_t0, &gflux_ipi_bench_t4);
    }
    crate::println!(
        "[gflux-monitor] IPI benchmark passed: sender={} receiver={} warmup={} samples={} vector=6 tsc_hz={}",
        sender_logical,
        receiver_logical,
        WARMUP,
        SAMPLES,
        crate::cpu::tsc_hz()
    );
}

/// The timestamp is taken at the beginning of the R0 notification handler.
/// Only the selected receiver writes this array, and only while the CPL3
/// sender has one outstanding request.
#[inline(always)]
pub fn mark_r0_entry(cpu: usize, timestamp: u64) {
    if !ACTIVE.load(Ordering::Acquire)
        || unsafe { gflux_ipi_bench_arm.load(Ordering::Relaxed) } != 1
        || unsafe { gflux_ipi_bench_receiver_cpu.load(Ordering::Relaxed) } != cpu as u64
    {
        return;
    }
    let index = unsafe { gflux_ipi_bench_index.load(Ordering::Acquire) as usize };
    if index < ROUNDS {
        unsafe { gflux_ipi_bench_r0[index].store(timestamp, Ordering::Release) };
    }
}

/// Called after Rust interrupt-return validation and before the assembly
/// epilogue. The remaining interval includes probe store/return, GPR pops,
/// SWAPGS, IRETQ, and the CPL3 probe prologue; it is not IRETQ alone.
#[inline(always)]
pub fn mark_r0_exit(cpu: usize, timestamp: u64) {
    if !ACTIVE.load(Ordering::Acquire)
        || unsafe { gflux_ipi_bench_receiver_cpu.load(Ordering::Relaxed) } != cpu as u64
    {
        return;
    }
    let index = unsafe { gflux_ipi_bench_index.load(Ordering::Acquire) as usize };
    if index < ROUNDS {
        unsafe { gflux_ipi_bench_r0_exit[index].store(timestamp, Ordering::Release) };
    }
}

fn summarize_empty() -> (u64, u64, u64, u64) {
    let mut values = [0_u64; SAMPLES];
    for (index, value) in values.iter_mut().enumerate() {
        *value = unsafe { gflux_ipi_bench_empty[index].load(Ordering::Acquire) };
    }
    summarize(&values)
}

fn print_delta(label: &str, start: &[AtomicU64; ROUNDS], end: &[AtomicU64; ROUNDS]) {
    let mut values = [0_u64; SAMPLES];
    for (sample, value) in values.iter_mut().enumerate() {
        let index = WARMUP + sample;
        let begin = start[index].load(Ordering::Acquire);
        let finish = end[index].load(Ordering::Acquire);
        assert!(begin != 0 && finish >= begin, "invalid IPI TSC order");
        *value = finish - begin;
    }
    let (minimum, median, p95, maximum) = summarize(&values);
    crate::println!(
        "[gflux-monitor] IPI: stage={} samples={} min={} median={} p95={} max={} tsc_ticks",
        label,
        SAMPLES,
        minimum,
        median,
        p95,
        maximum
    );
}

fn print_signed_delta(label: &str, start: &[AtomicU64; ROUNDS], end: &[AtomicU64; ROUNDS]) {
    let mut values = [0_i64; SAMPLES];
    for (sample, value) in values.iter_mut().enumerate() {
        let index = WARMUP + sample;
        let begin = start[index].load(Ordering::Acquire);
        let finish = end[index].load(Ordering::Acquire);
        assert!(begin != 0 && finish != 0, "missing IPI TSC stamp");
        let delta = i128::from(finish) - i128::from(begin);
        *value = i64::try_from(delta).expect("IPI interval exceeds i64");
    }
    let (minimum, median, p95, maximum) = summarize(&values);
    crate::println!(
        "[gflux-monitor] IPI: stage={} samples={} min={} median={} p95={} max={} tsc_ticks",
        label,
        SAMPLES,
        minimum,
        median,
        p95,
        maximum
    );
}
