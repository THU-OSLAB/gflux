//! Receiver-local phase timing for real Linux reschedule IPIs.
//! This is diagnostic code; production builds have no stamps or samples.

use core::sync::atomic::{AtomicU8, AtomicU32, Ordering};

const SAMPLES: usize = 512;
const RESCHEDULE_VECTOR: u8 = 3;

pub struct IpiPathProbe {
    count: AtomicU32,
    last_vector: AtomicU8,
    entry_to_dispatch: [AtomicU32; SAMPLES],
    dispatch: [AtomicU32; SAMPLES],
    dispatch_to_eoi: [AtomicU32; SAMPLES],
}

impl IpiPathProbe {
    pub const fn new() -> Self {
        Self {
            count: AtomicU32::new(0),
            last_vector: AtomicU8::new(u8::MAX),
            entry_to_dispatch: [const { AtomicU32::new(0) }; SAMPLES],
            dispatch: [const { AtomicU32::new(0) }; SAMPLES],
            dispatch_to_eoi: [const { AtomicU32::new(0) }; SAMPLES],
        }
    }

    #[inline(always)]
    pub fn mark_vector(&self, vector: u8) {
        self.last_vector.store(vector, Ordering::Relaxed);
    }

    pub fn record(
        &self,
        cpu: usize,
        entered_handler: bool,
        entry: u64,
        before_dispatch: u64,
        after_dispatch: u64,
        after_eoi: u64,
    ) {
        if !entered_handler || self.last_vector.load(Ordering::Relaxed) != RESCHEDULE_VECTOR {
            return;
        }
        // One pinned receiver writes this slot with IF=0; no locked RMW is
        // needed. Other CPUs do not inspect samples before the serial report.
        let index = self.count.load(Ordering::Relaxed) as usize;
        if index >= SAMPLES {
            return;
        }
        self.entry_to_dispatch[index].store(elapsed(entry, before_dispatch), Ordering::Relaxed);
        self.dispatch[index].store(elapsed(before_dispatch, after_dispatch), Ordering::Relaxed);
        self.dispatch_to_eoi[index].store(elapsed(after_dispatch, after_eoi), Ordering::Relaxed);
        self.count.store((index + 1) as u32, Ordering::Relaxed);
        if index + 1 == SAMPLES {
            let (pre_med, pre_p95) = summarize(&self.entry_to_dispatch);
            let (dispatch_med, dispatch_p95) = summarize(&self.dispatch);
            let (eoi_med, eoi_p95) = summarize(&self.dispatch_to_eoi);
            // Sum phases of the SAME sample before computing quantiles. Do not
            // add phase medians, or replicate a redundant total per CPU.
            let mut totals = [0_u32; SAMPLES];
            for (index, total) in totals.iter_mut().enumerate() {
                *total = self.entry_to_dispatch[index]
                    .load(Ordering::Relaxed)
                    .saturating_add(self.dispatch[index].load(Ordering::Relaxed))
                    .saturating_add(self.dispatch_to_eoi[index].load(Ordering::Relaxed));
            }
            totals.sort_unstable();
            let (total_med, total_p95) = (totals[SAMPLES / 2], totals[(SAMPLES - 1) * 95 / 100]);
            crate::println!(
                "[gflux-r0] ipi path probe: cpu={} vector={} samples={} pre_median={} pre_p95={} dispatch_median={} dispatch_p95={} eoi_median={} eoi_p95={} total_median={} total_p95={} cycles",
                cpu,
                RESCHEDULE_VECTOR,
                SAMPLES,
                pre_med,
                pre_p95,
                dispatch_med,
                dispatch_p95,
                eoi_med,
                eoi_p95,
                total_med,
                total_p95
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
