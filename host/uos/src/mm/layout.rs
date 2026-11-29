//! Supervisor mappings shared by every hardware root. Physical addresses in
//! PTEs/CR3 are never Rust pointers; access backing through the NX direct map.

pub const KERNEL_BASE: u64 = 0xffff_ffff_c000_0000;
pub const KERNEL_WINDOW: u64 = 4 * 1024 * 1024;
pub const DIRECT_BASE: u64 = 0xffff_8000_0000_0000;
// Mapping ceiling, not a fixed allocation. E820 selects a backed high-RAM extent
// and the Multiboot command line supplies its requested size at boot.
pub const DIRECT_SIZE: u64 = 64 * 1024 * 1024 * 1024;
const _: () = assert!(DIRECT_SIZE <= 1_u64 << crate::abi::GFLUX_MAX_PHYS_BITS);
pub const KERNEL_PML4_SLOT: usize = (KERNEL_BASE >> 39) as usize & 511;
pub const DIRECT_PML4_SLOT: usize = (DIRECT_BASE >> 39) as usize & 511;
// Keep the boot payload's physical backing below the GRUB module, but move
// its CPL3 addresses away from normal static ELF text/data at 4 MiB.
pub const PROBE_PHYSICAL_START: u64 = KERNEL_WINDOW;
pub const PROBE_START: u64 = 196 * 1024 * 1024;
pub const PROBE_END: u64 = PROBE_START + 4 * 1024 * 1024;
// The guest remains CPL3: use the upper part of the *lower canonical half*,
// disjoint from application PGD slots. The upper canonical half is host-only.
pub const R3_DIRECT_BASE: u64 = crate::mm::elf::LINUX_DIRECT_BASE;
pub const LINUX_SHARED_START: u64 = R3_DIRECT_BASE + crate::mm::elf::LINUX_IMAGE_START;
pub const LINUX_RAM_START: u64 = crate::mm::elf::LINUX_IMAGE_END;
// The legacy profile allocates contiguous low RAM. A separately requested
// high-memory profile selects a contiguous E820 range beyond the PCI hole.
pub const LINUX_PHYSICAL_LIMIT: u64 = crate::mm::MMIO_START;
// Layout ceiling only: runtime buffer admission uses the actual allocation end.
pub const LINUX_SHARED_END: u64 = R3_DIRECT_BASE + DIRECT_SIZE;

/// Multiboot v1 mem_upper is KiB above 1 MiB, bounded by the first RAM hole.
/// Round down, never up into firmware memory. This is a capacity, not a claim
/// that all QEMU -m bytes are usable (firmware and the loaded image consume RAM).
pub fn linux_ram_end(mem_upper_kib: u32) -> Option<u64> {
    let end =
        ((u64::from(mem_upper_kib) + 1024) * 1024).min(LINUX_PHYSICAL_LIMIT) & crate::mm::PAGE_MASK;
    (end > LINUX_RAM_START).then_some(end)
}

/// Choose a backed 2-MiB-aligned high-RAM allocation from one E820 entry. The
/// direct map is a ceiling; its unbacked portion is never touched.
pub fn high_ram_range(base: u64, length: u64, requested: u64) -> Option<(u64, u64)> {
    let huge = crate::mm::PMD_SIZE;
    let start = base.max(crate::mm::MMIO_END).checked_add(huge - 1)? & !(huge - 1);
    let end = base.checked_add(length)?.min(DIRECT_SIZE) & !(huge - 1);
    let selected_end = start.checked_add(requested)?;
    (selected_end <= end).then_some((start, selected_end))
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ReservedRange {
    pub start: u64,
    pub end: u64,
}

// The application roots do not inherit the kernel-only low MMIO alias.
// Only the actual shared probe mapping excludes application VMAs.
pub const USER_RESERVED: [ReservedRange; 1] = [ReservedRange {
    start: PROBE_START,
    end: PROBE_END,
}];
const _: () = assert!(KERNEL_PML4_SLOT == 511 && DIRECT_PML4_SLOT == 256);
const _: () = assert!(crate::mm::USER_END <= crate::mm::VMALLOC_START);
const _: () = assert!(crate::mm::VMALLOC_END <= R3_DIRECT_BASE);
const _: () = assert!(LINUX_SHARED_END < 1 << 47);
const _: () = assert!(KERNEL_WINDOW <= PROBE_PHYSICAL_START);

pub const fn probe_physical(address: u64) -> u64 {
    assert!(address >= PROBE_START && address < PROBE_END);
    address - PROBE_START + PROBE_PHYSICAL_START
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
    pub const fn linux_shared_address(address: u64) -> bool {
        (address >= LINUX_SHARED_START && address < R3_DIRECT_BASE + LINUX_PHYSICAL_LIMIT)
            || (address >= R3_DIRECT_BASE + crate::mm::MMIO_END && address < LINUX_SHARED_END)
    }

    use super::*;

    #[test]
    fn ram_allocation_tracks_boot_capacity_without_including_holes() {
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
    fn boot_ranges_match_l1_admission() {
        let boot = crate::abi::LinuxBootInfo::new();
        assert_eq!(boot.version, crate::abi::GFLUX_BOOT_VERSION);
        assert_eq!(boot.size, 160);
        assert_eq!(boot.rtc_seconds, u64::MAX);
        assert_eq!(boot.reserved_count as usize, USER_RESERVED.len());
        let mut previous = 0;
        for range in boot.reserved[..boot.reserved_count as usize]
            .iter()
            .copied()
        {
            assert!(range.start >= previous && range.end > range.start);
            assert!(range.end <= crate::mm::USER_END);
            assert!(range.start.is_multiple_of(crate::mm::PAGE_SIZE));
            assert!(range.end.is_multiple_of(crate::mm::PAGE_SIZE));
            assert!(!crate::mm::policy::tests::user_range_valid(
                range.start,
                crate::mm::PAGE_SIZE
            ));
            assert!(!crate::mm::policy::tests::user_range_valid(
                range.end - crate::mm::PAGE_SIZE,
                crate::mm::PAGE_SIZE
            ));
            previous = range.end;
        }
        for range in &boot.reserved[boot.reserved_count as usize..] {
            assert_eq!((range.start, range.end), (0, 0));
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
        assert_eq!(
            kernel_physical(KERNEL_BASE + KERNEL_WINDOW - 1),
            KERNEL_WINDOW - 1
        );
        assert_eq!(probe_physical(PROBE_END - 1), 8 * 1024 * 1024 - 1);
        assert!(linux_shared_address(LINUX_SHARED_START));
        assert!(linux_shared_address(LINUX_SHARED_END - 1));
        assert!(!linux_shared_address(PROBE_START));
        assert!(!linux_shared_address(PROBE_END - 1));
        assert!(!linux_shared_address(
            R3_DIRECT_BASE + crate::mm::MMIO_START
        ));
        assert!(linux_shared_address(R3_DIRECT_BASE + crate::mm::MMIO_END));
    }

    #[test]
    fn selects_only_backed_high_ram_with_variable_allocation_size() {
        const GIB: u64 = 1024 * 1024 * 1024;
        assert_eq!(
            high_ram_range(4 * GIB, 30 * GIB, 16 * GIB),
            Some((4 * GIB, 20 * GIB))
        );
        assert_eq!(
            high_ram_range(4 * GIB, 30 * GIB, 8 * GIB),
            Some((4 * GIB, 12 * GIB))
        );
        assert_eq!(
            high_ram_range(5 * GIB, 30 * GIB, 8 * GIB),
            Some((5 * GIB, 13 * GIB))
        );
        assert_eq!(high_ram_range(4 * GIB, 7 * GIB, 8 * GIB), None);
        assert_eq!(high_ram_range(64 * GIB, GIB, GIB), None);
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
