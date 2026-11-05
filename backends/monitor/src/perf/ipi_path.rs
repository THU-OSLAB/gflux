//! Receiver-local phase timing for real Linux reschedule IPIs.
//! This is diagnostic code; production builds have no stamps or samples.

use super::stats::{elapsed, summarize};

const SAMPLES: usize = 512;
const RESCHEDULE_VECTOR: u8 = 3;

crate::cpu::percpu::def_percpu! {
    static PROBE: IpiPathProbe = IpiPathProbe::new();
}

pub(crate) fn mark_vector(vector: u8) {
    PROBE.access().with_mut(|probe| probe.mark_vector(vector));
}

pub(crate) fn record(cpu: usize, entered: bool, entry: u64, dispatch: u64, end: u64, eoi: u64) {
    PROBE
        .access()
        .with_mut(|probe| probe.record(cpu, entered, entry, dispatch, end, eoi));
}

struct IpiPathProbe {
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
            let (_, pre_med, pre_p95, _) = summarize(&self.entry_to_dispatch);
            let (_, dispatch_med, dispatch_p95, _) = summarize(&self.dispatch);
            let (_, eoi_med, eoi_p95, _) = summarize(&self.dispatch_to_eoi);
            // Sum phases of the SAME sample before computing quantiles. Do not
            // add phase medians, or replicate a redundant total per CPU.
            let mut totals = [0_u32; SAMPLES];
            for (index, total) in totals.iter_mut().enumerate() {
                *total = self.entry_to_dispatch[index]
                    .saturating_add(self.dispatch[index])
                    .saturating_add(self.dispatch_to_eoi[index]);
            }
            let (_, total_med, total_p95, _) = summarize(&totals);
            crate::println!(
                "[gflux-monitor] ipi path probe: cpu={} vector={} samples={} pre_median={} pre_p95={} dispatch_median={} dispatch_p95={} eoi_median={} eoi_p95={} total_median={} total_p95={} tsc_ticks",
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
