//! Validation helpers for page-table pages lent to ring 3.

pub const ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
pub const PRESENT: u64 = 1;
pub const WRITABLE: u64 = 1 << 1;
pub const USER: u64 = 1 << 2;
pub const CACHE_DISABLE: u64 = 1 << 4;
pub const ACCESSED: u64 = 1 << 5;
pub const DIRTY: u64 = 1 << 6;
pub const HUGE: u64 = 1 << 7;
pub const NO_EXECUTE: u64 = 1 << 63;

pub const PAGE_TABLE_ENTRIES: usize = 512;
const PTE_HARDWARE_MUTABLE: u64 = ACCESSED | DIRTY;

fn entry_matches(actual: u64, expected: u64) -> bool {
    if expected == 0 {
        // Hardware cannot set A/D on a non-present leaf. Keep unowned slots
        // byte-for-byte zero so ring 3 cannot hide data behind the mask.
        actual == 0
    } else {
        actual & !PTE_HARDWARE_MUTABLE == expected & !PTE_HARDWARE_MUTABLE
    }
}

/// Validate an incrementally populated prefix whose frames advance by a fixed
/// stride. This supports repeated faults while rejecting holes, substitutions,
/// and speculative mappings beyond the committed prefix.
pub fn validate_lent_page_table_prefix(
    entries: &[u64; PAGE_TABLE_ENTRIES],
    populated: usize,
    first_frame: u64,
    frame_stride: u64,
    flags: u64,
) -> bool {
    if populated == 0 || populated > PAGE_TABLE_ENTRIES {
        return false;
    }
    entries.iter().enumerate().all(|(index, entry)| {
        let expected = if index < populated {
            (first_frame + index as u64 * frame_stride) | flags
        } else {
            0
        };
        entry_matches(*entry, expected)
    })
}

#[cfg(test)]
mod tests {
    /// Accept exactly one capability-authorized entry and require every other leaf
    /// to remain empty. Exact equality binds both the physical frame and all access
    /// flags, including U/S, write, execute-disable, and protection-key bits.
    pub fn validate_lent_page_table(
        entries: &[u64; PAGE_TABLE_ENTRIES],
        authorized_index: usize,
        authorized_entry: u64,
    ) -> bool {
        if authorized_index >= PAGE_TABLE_ENTRIES {
            return false;
        }
        entries.iter().enumerate().all(|(index, entry)| {
            let expected = if index == authorized_index {
                authorized_entry
            } else {
                0
            };
            entry_matches(*entry, expected)
        })
    }

    use super::*;

    const FRAME: u64 = 0x0400_0000;
    const PRESENT_WRITABLE_USER_NX: u64 = FRAME | 0x8000_0000_0000_0007;

    #[test]
    fn accepts_exact_capability_bound_leaf() {
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[7] = PRESENT_WRITABLE_USER_NX;
        assert!(validate_lent_page_table(
            &entries,
            7,
            PRESENT_WRITABLE_USER_NX
        ));
    }

    #[test]
    fn rejects_mapping_in_unowned_slot() {
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[7] = PRESENT_WRITABLE_USER_NX;
        entries[8] = PRESENT_WRITABLE_USER_NX;
        assert!(!validate_lent_page_table(
            &entries,
            7,
            PRESENT_WRITABLE_USER_NX
        ));
    }

    #[test]
    fn rejects_different_physical_frame() {
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[7] = PRESENT_WRITABLE_USER_NX + 0x1000;
        assert!(!validate_lent_page_table(
            &entries,
            7,
            PRESENT_WRITABLE_USER_NX
        ));
    }

    #[test]
    fn rejects_permission_bit_change() {
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[7] = PRESENT_WRITABLE_USER_NX & !(1 << 63);
        assert!(!validate_lent_page_table(
            &entries,
            7,
            PRESENT_WRITABLE_USER_NX
        ));
    }

    #[test]
    fn rejects_out_of_range_capability_index() {
        let entries = [0; PAGE_TABLE_ENTRIES];
        assert!(!validate_lent_page_table(&entries, PAGE_TABLE_ENTRIES, 0));
    }

    #[test]
    fn accepts_capability_bound_prefix() {
        const FRAME_STRIDE: u64 = 4096;
        const POPULATED: usize = 4;
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        for (index, entry) in entries.iter_mut().take(POPULATED).enumerate() {
            *entry = (FRAME + index as u64 * FRAME_STRIDE) | 0x8000_0000_0000_0007;
        }
        assert!(validate_lent_page_table_prefix(
            &entries,
            POPULATED,
            FRAME,
            FRAME_STRIDE,
            0x8000_0000_0000_0007
        ));
    }

    #[test]
    fn rejects_entry_beyond_committed_prefix() {
        const FLAGS: u64 = 0x8000_0000_0000_0007;
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[0] = FRAME | FLAGS;
        entries[1] = (FRAME + 4096) | FLAGS;
        assert!(!validate_lent_page_table_prefix(
            &entries, 1, FRAME, 4096, FLAGS
        ));
    }

    #[test]
    fn accepts_hardware_accessed_and_dirty_bits_on_authorized_leaf() {
        const FLAGS: u64 = 0x8000_0000_0000_0007;
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[0] = FRAME | FLAGS | ACCESSED | DIRTY;
        assert!(validate_lent_page_table_prefix(
            &entries, 1, FRAME, 4096, FLAGS
        ));
    }

    #[test]
    fn rejects_hardware_bits_in_unowned_empty_slot() {
        const FLAGS: u64 = 0x8000_0000_0000_0007;
        let mut entries = [0; PAGE_TABLE_ENTRIES];
        entries[0] = FRAME | FLAGS;
        entries[1] = ACCESSED;
        assert!(!validate_lent_page_table_prefix(
            &entries, 1, FRAME, 4096, FLAGS
        ));
    }
}
