//! Feature-gated R0 exception-delegation timing. No production hot-path cost.

use super::stats::{elapsed, summarize};

const SAMPLES: usize = 64;
const PHASES: usize = 6;

crate::cpu::percpu::def_percpu! {
    static PROBE: ExceptionProbe = ExceptionProbe::new();
}

pub(crate) fn record(cpu: usize, vector: u64, stamps: [u64; PHASES]) {
    PROBE
        .access()
        .with_mut(|probe| probe.record(cpu, vector, stamps));
}

struct ExceptionProbe {
    count: usize,
    durations: [[u32; SAMPLES]; PHASES - 1],
}

impl ExceptionProbe {
    pub const fn new() -> Self {
        Self {
            count: 0,
            durations: [[0; SAMPLES]; PHASES - 1],
        }
    }

    /// Each timestamp brackets one phase in `deliver_linux_exception`.
    pub fn record(&mut self, cpu: usize, vector: u64, stamps: [u64; PHASES]) {
        if vector != 14 {
            return;
        }
        let index = self.count;
        if index >= SAMPLES {
            return;
        }
        assert!(
            stamps.windows(2).all(|pair| pair[0] <= pair[1]),
            "non-monotonic exception timestamps"
        );
        for phase in 0..PHASES - 1 {
            self.durations[phase][index] = elapsed(stamps[phase], stamps[phase + 1]);
        }
        self.count = index + 1;
        if index + 1 == SAMPLES {
            let read = summarize(&self.durations[0]);
            let admit = summarize(&self.durations[1]);
            let snapshot = summarize(&self.durations[2]);
            let copy = summarize(&self.durations[3]);
            let finish = summarize(&self.durations[4]);
            // Receiver-local ordered intervals telescope to the total.
            // Keep all 64 samples, but do not replicate a redundant array in
            // every CPU area. Preserve sample pairing before summarizing.
            let mut totals = [0_u32; SAMPLES];
            for (index, total) in totals.iter_mut().enumerate() {
                for phase in &self.durations {
                    *total = total.saturating_add(phase[index]);
                }
            }
            let total = summarize(&totals);
            crate::println!(
                "[gflux-monitor] exception path probe: cpu={} vector=14 samples={} read_median={} admit_median={} snapshot_median={} copy_median={} finish_median={} total_median={} total_p95={} tsc_ticks",
                cpu,
                SAMPLES,
                read.1,
                admit.1,
                snapshot.1,
                copy.1,
                finish.1,
                total.1,
                total.2
            );
        }
    }
}
