//! Allocation-free TSC summaries. Quantiles retain the existing index rule.

pub(super) fn summarize<T: Copy + Ord, const N: usize>(values: &[T; N]) -> (T, T, T, T) {
    assert!(N != 0, "empty timing samples");
    // Do not sort the source: another summary may combine phases from the
    // same sample. Summing sorted phases or their medians breaks pairing.
    let mut sorted = *values;
    sorted.sort_unstable();
    (
        sorted[0],
        sorted[N / 2],
        sorted[(N - 1) * 95 / 100],
        sorted[N - 1],
    )
}

#[cfg(any(test, feature = "ipi-path-probe", feature = "exception-probe"))]
pub(super) fn elapsed(start: u64, end: u64) -> u32 {
    end.saturating_sub(start).min(u64::from(u32::MAX)) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quantiles_preserve_source_pairing_and_signed_values() {
        let values = [20_i64, -10, 5, 0, 100];
        assert_eq!(summarize(&values), (-10, 5, 20, 100));
        assert_eq!(values, [20, -10, 5, 0, 100]);
        assert_eq!(summarize(&[7_u32]), (7, 7, 7, 7));
    }

    #[test]
    fn elapsed_saturates_and_bounds_compact_samples() {
        assert_eq!(elapsed(12, 10), 0);
        assert_eq!(elapsed(10, 12), 2);
        assert_eq!(elapsed(0, u64::MAX), u32::MAX);
    }

    #[test]
    #[should_panic(expected = "empty timing samples")]
    fn rejects_empty_quantiles() {
        summarize::<u64, 0>(&[]);
    }
}
