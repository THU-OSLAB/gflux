//! MSI-X message policy for the fixed single-VM inventory.
// Resource budget, not a PCI table-size limit. Table entries may outnumber
// routes; generic Linux may fall back to a shared virtqueue interrupt.
pub const SLOTS: usize = gflux_abi::uos::notify::NOTIFY_DEVICE_COUNT;
// host-only IDT range, below the timer/notification gates at 0xef..0xf8.
pub const HARD_VECTOR: u8 = 0xb0;
pub const ENTRY_BYTES: u64 = 16;
pub const REGISTER_BYTES: u64 = 4;
pub const CONTROL_OFFSET: u64 = 12;
pub const CONTROL_FIELD: usize = 3;
pub const MASKED: u32 = 1;
const MSI_ADDRESS_BASE: u32 = 0xfee0_0000;
const MSI_DESTINATION_SHIFT: u32 = 12;
const _: () = assert!(HARD_VECTOR as usize + SLOTS <= 0xef);
const _: () = assert!(gflux_abi::uos::notify::NOTIFY_DEVICE_BASE as usize + SLOTS <= 64);

/// xAPIC physical destination, fixed delivery, edge triggered (Intel SDM
/// vol. 3, Message Signaled Interrupts). No caller-selected destination/vector.
pub const fn message(destination: u8, slot: usize) -> [u32; 3] {
    [
        MSI_ADDRESS_BASE | (destination as u32) << MSI_DESTINATION_SHIFT,
        0,
        HARD_VECTOR as u32 + slot as u32,
    ]
}

pub fn write_allowed(
    current: [u32; 4],
    field: usize,
    value: u32,
    expected: Option<[u32; 3]>,
) -> bool {
    if field == CONTROL_FIELD && value == MASKED {
        return true; // Masking is always safe, including unallocated entries.
    }
    let Some(expected) = expected else {
        return false;
    };
    if field == CONTROL_FIELD {
        value == 0 && current[..3] == expected
    } else {
        field < CONTROL_FIELD && current[CONTROL_FIELD] & MASKED != 0 && value == expected[field]
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mask_before_program_and_validate_before_unmask() {
        let expected = message(3, 7);
        assert_eq!(expected, [0xfee0_3000, 0, 0xb7]);
        let mut table = [0, 0, 0, 1];
        assert!(write_allowed(table, 3, 1, None));
        assert!(!write_allowed(table, 3, 0, None));
        for field in 0..3 {
            assert!(!write_allowed(table, 3, 0, Some(expected)));
            assert!(!write_allowed(
                table,
                field,
                expected[field] ^ 1,
                Some(expected)
            ));
            assert!(write_allowed(table, field, expected[field], Some(expected)));
            table[field] = expected[field];
        }
        assert!(write_allowed(table, 3, 0, Some(expected)));
        table[3] = 0;
        assert!(!write_allowed(table, 0, expected[0], Some(expected)));
        assert!(!write_allowed(table, 3, 2, Some(expected)));
        assert!(!write_allowed(table, 4, 0, Some(expected)));
    }
}
