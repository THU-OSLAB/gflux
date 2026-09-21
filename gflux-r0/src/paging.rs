//! Validation helpers for page-table pages lent to ring 3.

pub const PAGE_TABLE_ENTRIES: usize = 512;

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
        *entry == expected
    })
}

#[cfg(test)]
mod tests {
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
}
