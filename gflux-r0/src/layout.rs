//! Supervisor mappings shared by every hardware root. Physical addresses in
//! PTEs/CR3 are never Rust pointers; access backing through the NX direct map.

pub const KERNEL_BASE: u64 = 0xffff_ffff_c000_0000;
pub const KERNEL_WINDOW: u64 = 2 * 1024 * 1024;
pub const DIRECT_BASE: u64 = 0xffff_8000_0000_0000;
pub const DIRECT_SIZE: u64 = 4 * 1024 * 1024 * 1024;
pub const KERNEL_PML4_SLOT: usize = (KERNEL_BASE >> 39) as usize & 511;
pub const DIRECT_PML4_SLOT: usize = (DIRECT_BASE >> 39) as usize & 511;
// Keep the boot payload's physical backing below the GRUB module, but move
// its CPL3 addresses away from normal static ELF text/data at 4 MiB.
pub const PROBE_PHYSICAL_START: u64 = 2 * 1024 * 1024;
pub const PROBE_START: u64 = 196 * 1024 * 1024;
pub const PROBE_END: u64 = PROBE_START + 4 * 1024 * 1024;
// R3 remains CPL3: use the upper part of the *lower canonical half*,
// disjoint from application PGD slots. The upper canonical half is R0-only.
pub const R3_DIRECT_BASE: u64 = 0x7000_0000_0000;
pub const LINUX_SHARED_START: u64 = R3_DIRECT_BASE + crate::elf::LINUX_IMAGE_START;
pub const LINUX_RAM_START: u64 = crate::elf::LINUX_IMAGE_END;
// This bootstrap only leases contiguous low RAM. The PCI/MMIO aperture and
// RAM above it are not part of the R3 direct map, even on a larger machine.
pub const LINUX_PHYSICAL_LIMIT: u64 = crate::linux_mm::MMIO_START;
// Layout ceiling only: runtime buffer admission uses the actual lease end.
pub const LINUX_SHARED_END: u64 = R3_DIRECT_BASE + LINUX_PHYSICAL_LIMIT;

/// Multiboot v1 mem_upper is KiB above 1 MiB, bounded by the first RAM hole.
/// Round down, never up into firmware memory. This is a capacity, not a claim
/// that all QEMU -m bytes are usable (firmware and the loaded image consume RAM).
pub fn linux_ram_end(mem_upper_kib: u32) -> Option<u64> {
    let end = ((u64::from(mem_upper_kib) + 1024) * 1024).min(LINUX_PHYSICAL_LIMIT)
        & crate::linux_mm::PAGE_MASK;
    (end > LINUX_RAM_START).then_some(end)
}
#[repr(C)]
#[derive(Clone, Copy)]
pub struct ReservedRange {
    pub start: u64,
    pub end: u64,
}

// Export exactly the hardware-root exclusions to Linux's VMA allocator.
pub const USER_RESERVED: [ReservedRange; 2] = [
    ReservedRange {
        start: PROBE_START,
        end: PROBE_END,
    },
    ReservedRange {
        start: crate::linux_mm::MMIO_START,
        end: crate::linux_mm::MMIO_END,
    },
];
const _: () = assert!(crate::linux_mm::USER_END <= crate::linux_mm::VMALLOC_START);
const _: () = assert!(crate::linux_mm::VMALLOC_END <= R3_DIRECT_BASE);
const _: () = assert!(LINUX_SHARED_END < 1 << 47);
const _: () = assert!(KERNEL_WINDOW <= PROBE_PHYSICAL_START);

pub const fn probe_physical(address: u64) -> u64 {
    assert!(address >= PROBE_START && address < PROBE_END);
    address - PROBE_START + PROBE_PHYSICAL_START
}

pub const fn linux_shared_address(address: u64) -> bool {
    address >= LINUX_SHARED_START && address < LINUX_SHARED_END
}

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
    fn ram_lease_tracks_boot_capacity_without_including_holes() {
        const MIB: u64 = 1024 * 1024;
        for size in [256, 512, 1024, 2048] {
            // A typical PC firmware reserves 128 KiB at the end of low RAM.
            let upper = size * 1024 - 1024 - 128;
            assert_eq!(
                linux_ram_end(upper),
                Some(u64::from(size) * MIB - 128 * 1024)
            );
        }
        assert_eq!(linux_ram_end(128 * 1024 - 1024), None);
        assert_eq!(linux_ram_end(0), None);
        assert_eq!(linux_ram_end(128 * 1024 - 1023), None);
        assert_eq!(
            linux_ram_end(128 * 1024 - 1017),
            Some(LINUX_RAM_START + 4096)
        );
        assert_eq!(linux_ram_end(u32::MAX), Some(LINUX_PHYSICAL_LIMIT));
    }

    #[test]
    fn boot_ranges_match_monitor_admission() {
        let boot = crate::abi::LinuxBootInfo::new();
        assert_eq!(boot.version, crate::abi::GFLUX_BOOT_VERSION);
        assert_eq!(boot.size, 104);
        assert_eq!(boot.reserved_count as usize, USER_RESERVED.len());
        let mut previous = 0;
        for range in boot.reserved {
            assert!(range.start >= previous && range.end > range.start);
            assert!(range.end <= crate::linux_mm::USER_END);
            assert!(range.start.is_multiple_of(crate::linux_mm::PAGE_SIZE));
            assert!(range.end.is_multiple_of(crate::linux_mm::PAGE_SIZE));
            assert!(!crate::linux_mm::user_range_valid(
                range.start,
                crate::linux_mm::PAGE_SIZE
            ));
            assert!(!crate::linux_mm::user_range_valid(
                range.end - crate::linux_mm::PAGE_SIZE,
                crate::linux_mm::PAGE_SIZE
            ));
            previous = range.end;
        }
    }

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
        assert_eq!(probe_physical(PROBE_START), PROBE_PHYSICAL_START);
        assert_eq!(probe_physical(PROBE_END - 1), 6 * 1024 * 1024 - 1);
        assert!(linux_shared_address(LINUX_SHARED_START));
        assert!(linux_shared_address(LINUX_SHARED_END - 1));
        assert!(!linux_shared_address(PROBE_START));
        assert!(!linux_shared_address(PROBE_END - 1));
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
