//! Supervisor mappings shared by every hardware root. Physical addresses in
//! PTEs/CR3 are never Rust pointers; access backing through the NX direct map.

pub const KERNEL_BASE: u64 = 0xffff_ffff_c000_0000;
pub const KERNEL_WINDOW: u64 = 2 * 1024 * 1024;
pub const DIRECT_BASE: u64 = 0xffff_8000_0000_0000;
pub const DIRECT_SIZE: u64 = 4 * 1024 * 1024 * 1024;
pub const KERNEL_PML4_SLOT: usize = (KERNEL_BASE >> 39) as usize & 511;
pub const DIRECT_PML4_SLOT: usize = (DIRECT_BASE >> 39) as usize & 511;

pub const fn kernel_physical(address: u64) -> u64 {
    assert!(address >= KERNEL_BASE && address - KERNEL_BASE < KERNEL_WINDOW);
    address - KERNEL_BASE
}

pub const fn direct_address(physical: u64) -> u64 {
    assert!(physical < DIRECT_SIZE);
    DIRECT_BASE + physical
}

pub fn physical_pointer<T>(physical: u64) -> *mut T {
    direct_address(physical) as *mut T
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn physical_and_virtual_domains_are_distinct() {
        assert_eq!(kernel_physical(KERNEL_BASE + 0x101000), 0x101000);
        assert_eq!(direct_address(0), DIRECT_BASE);
        assert_eq!(
            direct_address(DIRECT_SIZE - 1),
            DIRECT_BASE + DIRECT_SIZE - 1
        );
        assert_eq!(KERNEL_PML4_SLOT, 511);
        assert_eq!(DIRECT_PML4_SLOT, 256);
    }

    #[test]
    #[should_panic]
    fn reject_physical_as_kernel_pointer() {
        kernel_physical(0x101000);
    }

    #[test]
    #[should_panic]
    fn reject_unmapped_physical_address() {
        direct_address(DIRECT_SIZE);
    }
}
