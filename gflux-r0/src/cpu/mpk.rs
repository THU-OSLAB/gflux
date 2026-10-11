//! Architecture-independent MPK entry and PKRU bit manipulation.

pub const GFLUX_APP_PKEY: ProtectionKey = ProtectionKey(1);
pub const GFLUX_KERNEL_PKRU: u32 = 0;
pub const GFLUX_APP_PKRU: u32 = 0xffff_ffe3;

const PTE_PKEY_SHIFT: u32 = 59;
const PTE_PKEY_MASK: u64 = 0xf_u64 << PTE_PKEY_SHIFT;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ProtectionKey(u8);

impl ProtectionKey {}

pub const fn pte_with_key(entry: u64, key: ProtectionKey) -> u64 {
    (entry & !PTE_PKEY_MASK) | ((key.0 as u64) << PTE_PKEY_SHIFT)
}

pub const fn valid_gflux_pkru(pkru: u32) -> bool {
    pkru == GFLUX_KERNEL_PKRU || pkru == GFLUX_APP_PKRU
}

#[cfg(test)]
mod tests {
    pub const MAX_PKEYS: u8 = 16;
    pub const GFLUX_KERNEL_PKEY: ProtectionKey = ProtectionKey(0);
    pub const GFLUX_SHARED_PKEY: ProtectionKey = ProtectionKey(2);
    const PKRU_BITS_PER_KEY: u32 = 2;
    const PKRU_ACCESS_DISABLE: u32 = 1;
    const PKRU_WRITE_DISABLE: u32 = 1 << 1;
    #[derive(Clone, Copy, Debug, Eq, PartialEq)]
    pub enum ProtectionKeyError {
        OutOfRange,
    }

    // Helpers for the host model tests, absent from the R0 runtime API.
    impl ProtectionKey {
        pub const fn new(key: u8) -> Result<Self, ProtectionKeyError> {
            if key < MAX_PKEYS {
                Ok(Self(key))
            } else {
                Err(ProtectionKeyError::OutOfRange)
            }
        }
    }

    pub const fn pte_key(entry: u64) -> ProtectionKey {
        ProtectionKey(((entry & PTE_PKEY_MASK) >> PTE_PKEY_SHIFT) as u8)
    }

    pub const fn pkru_disable_access(pkru: u32, key: ProtectionKey) -> u32 {
        pkru | (PKRU_ACCESS_DISABLE << ((key.0 as u32) * PKRU_BITS_PER_KEY))
    }

    pub const fn pkru_disable_write(pkru: u32, key: ProtectionKey) -> u32 {
        pkru | (PKRU_WRITE_DISABLE << ((key.0 as u32) * PKRU_BITS_PER_KEY))
    }

    pub const fn pkru_allows_read(pkru: u32, key: ProtectionKey) -> bool {
        pkru & (PKRU_ACCESS_DISABLE << ((key.0 as u32) * PKRU_BITS_PER_KEY)) == 0
    }

    pub const fn pkru_allows_write(pkru: u32, key: ProtectionKey) -> bool {
        let denied =
            (PKRU_ACCESS_DISABLE | PKRU_WRITE_DISABLE) << ((key.0 as u32) * PKRU_BITS_PER_KEY);
        pkru & denied == 0
    }

    use super::*;

    #[test]
    fn rejects_out_of_range_key() {
        assert_eq!(
            ProtectionKey::new(MAX_PKEYS),
            Err(ProtectionKeyError::OutOfRange)
        );
    }

    #[test]
    fn pte_key_replacement_preserves_other_bits() {
        const ENTRY: u64 = 0x8000_0000_1234_5007;
        let with_key = pte_with_key(ENTRY, GFLUX_APP_PKEY);
        assert_eq!(pte_key(with_key), GFLUX_APP_PKEY);
        assert_eq!(with_key & !PTE_PKEY_MASK, ENTRY & !PTE_PKEY_MASK);
        assert_eq!(
            pte_key(pte_with_key(with_key, GFLUX_KERNEL_PKEY)),
            GFLUX_KERNEL_PKEY
        );
    }

    #[test]
    fn pkru_access_disable_blocks_reads_and_writes() {
        let pkru = pkru_disable_access(0, GFLUX_APP_PKEY);
        assert!(!pkru_allows_read(pkru, GFLUX_APP_PKEY));
        assert!(!pkru_allows_write(pkru, GFLUX_APP_PKEY));
        assert!(pkru_allows_read(pkru, GFLUX_KERNEL_PKEY));
    }

    #[test]
    fn pkru_write_disable_keeps_reads_enabled() {
        let pkru = pkru_disable_write(0, GFLUX_APP_PKEY);
        assert!(pkru_allows_read(pkru, GFLUX_APP_PKEY));
        assert!(!pkru_allows_write(pkru, GFLUX_APP_PKEY));
    }

    #[test]
    fn gflux_app_policy_matches_kernel_app_and_shared_domains() {
        assert!(!pkru_allows_read(GFLUX_APP_PKRU, GFLUX_KERNEL_PKEY));
        assert!(pkru_allows_read(GFLUX_APP_PKRU, GFLUX_APP_PKEY));
        assert!(pkru_allows_write(GFLUX_APP_PKRU, GFLUX_APP_PKEY));
        assert!(pkru_allows_read(GFLUX_APP_PKRU, GFLUX_SHARED_PKEY));
        assert!(!pkru_allows_write(GFLUX_APP_PKRU, GFLUX_SHARED_PKEY));
        assert!(valid_gflux_pkru(GFLUX_KERNEL_PKRU));
        assert!(valid_gflux_pkru(GFLUX_APP_PKRU));
        assert!(!valid_gflux_pkru(GFLUX_APP_PKRU ^ 1));
    }
}
