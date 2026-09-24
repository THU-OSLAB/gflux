//! Receiver-local phase timing for real Linux reschedule IPIs.
//! This is diagnostic code; production builds have no stamps or samples.

const SAMPLES: usize = 512;
const RESCHEDULE_VECTOR: u8 = 3;

pub struct IpiPathProbe {
    count: usize,
    last_vector: Option<u8>,
    entry_to_dispatch: [u32; SAMPLES],
    dispatch: [u32; SAMPLES],
    dispatch_to_eoi: [u32; SAMPLES],
}

impl IpiPathProbe {
    pub const fn new() -> Self {
        Self {
            count: 0,
            last_vector: None,
            entry_to_dispatch: [0; SAMPLES],
            dispatch: [0; SAMPLES],
            dispatch_to_eoi: [0; SAMPLES],
        }
    }

    #[inline(always)]
    pub fn mark_vector(&mut self, vector: u8) {
        self.last_vector = Some(vector);
    }

    pub fn record(
        &mut self,
        cpu: usize,
        entered_handler: bool,
        entry: u64,
        before_dispatch: u64,
        after_dispatch: u64,
        after_eoi: u64,
    ) {
        if !entered_handler || self.last_vector != Some(RESCHEDULE_VECTOR) {
            return;
        }
        // The owning CPU holds the checked local mutable borrow; no remote
        // reader observes these samples.
        let index = self.count;
        if index >= SAMPLES {
            return;
        }
        self.entry_to_dispatch[index] = elapsed(entry, before_dispatch);
        self.dispatch[index] = elapsed(before_dispatch, after_dispatch);
        self.dispatch_to_eoi[index] = elapsed(after_dispatch, after_eoi);
        self.count = index + 1;
        if index + 1 == SAMPLES {
            let (pre_med, pre_p95) = summarize(&self.entry_to_dispatch);
            let (dispatch_med, dispatch_p95) = summarize(&self.dispatch);
            let (eoi_med, eoi_p95) = summarize(&self.dispatch_to_eoi);
            // Sum phases of the SAME sample before computing quantiles. Do not
            // add phase medians, or replicate a redundant total per CPU.
            let mut totals = [0_u32; SAMPLES];
            for (index, total) in totals.iter_mut().enumerate() {
                *total = self.entry_to_dispatch[index]
                    .saturating_add(self.dispatch[index])
                    .saturating_add(self.dispatch_to_eoi[index]);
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

fn summarize(values: &[u32; SAMPLES]) -> (u32, u32) {
    let mut samples = *values;
    samples.sort_unstable();
    (samples[SAMPLES / 2], samples[(SAMPLES - 1) * 95 / 100])
}
