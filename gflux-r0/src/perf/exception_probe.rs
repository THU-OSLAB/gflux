//! Feature-gated R0 exception-delegation timing. No production hot-path cost.

use core::sync::atomic::{AtomicU32, Ordering};

const SAMPLES: usize = 64;
const PHASES: usize = 6;

pub struct ExceptionProbe {
    count: AtomicU32,
    durations: [[AtomicU32; SAMPLES]; PHASES],
}

impl ExceptionProbe {
    pub const fn new() -> Self {
        Self {
            count: AtomicU32::new(0),
            durations: [const { [const { AtomicU32::new(0) }; SAMPLES] }; PHASES],
        }
    }

    /// Each timestamp brackets one phase in `deliver_linux_exception`.
    pub fn record(&self, cpu: usize, vector: u64, stamps: [u64; PHASES]) {
        if vector != 14 {
            return;
        }
        let index = self.count.load(Ordering::Relaxed) as usize;
        if index >= SAMPLES {
            return;
        }
        for phase in 0..PHASES - 1 {
            self.durations[phase][index]
                .store(elapsed(stamps[phase], stamps[phase + 1]), Ordering::Relaxed);
        }
        self.durations[PHASES - 1][index]
            .store(elapsed(stamps[0], stamps[PHASES - 1]), Ordering::Relaxed);
        self.count.store((index + 1) as u32, Ordering::Relaxed);
        if index + 1 == SAMPLES {
            let read = summarize(&self.durations[0]);
            let admit = summarize(&self.durations[1]);
            let snapshot = summarize(&self.durations[2]);
            let copy = summarize(&self.durations[3]);
            let finish = summarize(&self.durations[4]);
            let total = summarize(&self.durations[5]);
            crate::println!(
                "[gflux-r0] exception path probe: cpu={} vector=14 samples={} read_median={} admit_median={} snapshot_median={} copy_median={} finish_median={} total_median={} total_p95={} cycles",
                cpu,
                SAMPLES,
                read.0,
                admit.0,
                snapshot.0,
                copy.0,
                finish.0,
                total.0,
                total.1
            );
        }
    }
}

fn elapsed(start: u64, end: u64) -> u32 {
    end.saturating_sub(start).min(u64::from(u32::MAX)) as u32
}

fn summarize(values: &[AtomicU32; SAMPLES]) -> (u32, u32) {
    let mut samples = [0_u32; SAMPLES];
    for (sample, value) in samples.iter_mut().zip(values) {
        *sample = value.load(Ordering::Relaxed);
    }
    samples.sort_unstable();
    (samples[SAMPLES / 2], samples[(SAMPLES - 1) * 95 / 100])
}
