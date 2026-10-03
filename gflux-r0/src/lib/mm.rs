//! Shared virtual-memory layout and range validation. R0 does not decode Linux PTEs.

pub const PAGE_SIZE: u64 = 4096;
pub const PAGE_SHIFT: u32 = 12;
pub const INDEX_BITS: u32 = 9;
pub const PMD_SHIFT: u32 = PAGE_SHIFT + INDEX_BITS;
pub const PUD_SHIFT: u32 = PMD_SHIFT + INDEX_BITS;
pub const PGD_SHIFT: u32 = PUD_SHIFT + INDEX_BITS;
pub const ENTRIES: usize = 512;
pub const INDEX_MASK: u64 = ENTRIES as u64 - 1;
pub const PAGE_MASK: u64 = !(PAGE_SIZE - 1);
pub const PMD_SIZE: u64 = 1 << PMD_SHIFT;
pub const USER_END: u64 = 0x6000_0000_0000;
pub const VMALLOC_START: u64 = 0x6800_0000_0000;
pub const VMALLOC_END: u64 = 0x7000_0000_0000;
// Only the actual shared low ranges remain reserved, not the entire first GiB.
// Linux image/RAM and the relocated boot payload still need separate VMAs.
#[cfg(test)]
use crate::layout::{LINUX_SHARED_END, LINUX_SHARED_START, PROBE_END, PROBE_START};
pub const IDENTITY_END: u64 = 1 << PUD_SHIFT;
pub const MMIO_START: u64 = 3 * IDENTITY_END;
pub const MMIO_END: u64 = 4 * IDENTITY_END;

/// A guest has no host VMA reservation to duplicate. Linux owns the VMA tree;
/// r0 admits only ranges that cannot replace infrastructure mappings.
pub fn user_range_valid(address: u64, length: u64) -> bool {
    let Some(end) = address.checked_add(length) else {
        return false;
    };
    length != 0
        && address.is_multiple_of(PAGE_SIZE)
        && length.is_multiple_of(PAGE_SIZE)
        && end <= USER_END
        && crate::layout::USER_RESERVED
            .iter()
            .all(|range| address >= range.end || end <= range.start)
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn accepts_only_nonoverlapping_application_intervals() {
        assert!(user_range_valid(0, PAGE_SIZE));
        assert!(user_range_valid(0x100000, PAGE_SIZE));
        assert!(user_range_valid(0, PROBE_START));
        assert!(user_range_valid(4 * 1024 * 1024, PAGE_SIZE));
        assert!(user_range_valid(PROBE_END, PAGE_SIZE));
        assert!(user_range_valid(IDENTITY_END, PAGE_SIZE));
        assert!(user_range_valid(MMIO_START - PAGE_SIZE, 2 * PAGE_SIZE));
        assert!(user_range_valid(MMIO_END - PMD_SIZE, PMD_SIZE));
        assert!(user_range_valid(MMIO_END, PAGE_SIZE));
        assert!(user_range_valid(USER_END - PAGE_SIZE, PAGE_SIZE));
        for (address, length) in [
            (LINUX_SHARED_START, PAGE_SIZE),
            (LINUX_SHARED_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (LINUX_SHARED_END - PAGE_SIZE, 2 * PAGE_SIZE),
            (PROBE_START, PAGE_SIZE),
            (PROBE_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (PROBE_END - PAGE_SIZE, 2 * PAGE_SIZE),
            (VMALLOC_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (USER_END, PAGE_SIZE),
            (u64::MAX - PAGE_SIZE + 1, PAGE_SIZE),
            (IDENTITY_END, 0),
            (IDENTITY_END + 1, PAGE_SIZE),
            (IDENTITY_END, PAGE_SIZE - 1),
        ] {
            assert!(!user_range_valid(address, length));
        }
    }
}
