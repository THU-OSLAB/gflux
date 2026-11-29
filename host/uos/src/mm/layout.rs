//! Supervisor mappings shared by every hardware root. Physical addresses in
//! PTEs/CR3 are never Rust pointers; access backing through the NX direct map.

use gflux_abi::uos::boot::ReservedRange;

pub const PAGE_SIZE: u64 = 4096;
pub const PAGE_SHIFT: u32 = 12;
pub const INDEX_BITS: u32 = 9;
pub const PMD_SHIFT: u32 = PAGE_SHIFT + INDEX_BITS;
pub const PUD_SHIFT: u32 = PMD_SHIFT + INDEX_BITS;
pub const PGD_SHIFT: u32 = PUD_SHIFT + INDEX_BITS;
pub const PAGE_MASK: u64 = !(PAGE_SIZE - 1);
pub const PMD_SIZE: u64 = 1 << PMD_SHIFT;
pub const USER_END: u64 = 0x6000_0000_0000;
pub const VMALLOC_START: u64 = 0x6800_0000_0000;
pub const VMALLOC_END: u64 = 0x7000_0000_0000;
// Only the actual shared low ranges remain reserved, not the entire first GiB.
// Linux image/RAM and the relocated boot payload still need separate VMAs.
pub const IDENTITY_END: u64 = 1 << PUD_SHIFT;
pub const MMIO_START: u64 = 3 * IDENTITY_END;
pub const MMIO_END: u64 = 4 * IDENTITY_END;

pub const KERNEL_BASE: u64 = 0xffff_ffff_c000_0000;
pub const KERNEL_WINDOW: u64 = 4 * 1024 * 1024;
pub const DIRECT_BASE: u64 = 0xffff_8000_0000_0000;
// Mapping ceiling, not a fixed allocation. E820 selects a backed high-RAM extent
// and the Multiboot command line supplies its requested size at boot.
pub const DIRECT_SIZE: u64 = 64 * 1024 * 1024 * 1024;
const _: () = assert!(DIRECT_SIZE <= 1_u64 << gflux_abi::uos::abi::MAX_PHYS_BITS);
pub const KERNEL_PML4_SLOT: usize = (KERNEL_BASE >> 39) as usize & 511;
pub const DIRECT_PML4_SLOT: usize = (DIRECT_BASE >> 39) as usize & 511;
// Keep the boot payload's physical backing below the GRUB module, but move
// its CPL3 addresses away from normal static ELF text/data at 4 MiB.
pub const PROBE_PHYSICAL_START: u64 = KERNEL_WINDOW;
pub const PROBE_START: u64 = 196 * 1024 * 1024;
pub const PROBE_END: u64 = PROBE_START + 4 * 1024 * 1024;
// The guest remains CPL3: use the upper part of the *lower canonical half*,
// disjoint from application PGD slots. The upper canonical half is host-only.
pub const GUEST_DIRECT_BASE: u64 = gflux_abi::elf::LINUX_DIRECT_BASE;
pub const LINUX_SHARED_START: u64 = GUEST_DIRECT_BASE + gflux_abi::elf::LINUX_IMAGE_START;
pub const LINUX_RAM_START: u64 = gflux_abi::elf::LINUX_IMAGE_END;
// The legacy profile allocates contiguous low RAM. A separately requested
// high-memory profile selects a contiguous E820 range beyond the PCI hole.
pub const LINUX_PHYSICAL_LIMIT: u64 = MMIO_START;
// Layout ceiling only: runtime buffer admission uses the actual allocation end.
pub const LINUX_SHARED_END: u64 = GUEST_DIRECT_BASE + DIRECT_SIZE;

/// Multiboot v1 mem_upper is KiB above 1 MiB, bounded by the first RAM hole.
/// Round down, never up into firmware memory. This is a capacity, not a claim
/// that all QEMU -m bytes are usable (firmware and the loaded image consume RAM).
pub fn linux_ram_end(mem_upper_kib: u32) -> Option<u64> {
    let end = ((u64::from(mem_upper_kib) + 1024) * 1024).min(LINUX_PHYSICAL_LIMIT) & PAGE_MASK;
    (end > LINUX_RAM_START).then_some(end)
}

/// Choose a backed 2-MiB-aligned high-RAM allocation from one E820 entry. The
/// direct map is a ceiling; its unbacked portion is never touched.
pub fn high_ram_range(base: u64, length: u64, requested: u64) -> Option<(u64, u64)> {
    let huge = PMD_SIZE;
    let start = base.max(MMIO_END).checked_add(huge - 1)? & !(huge - 1);
    let end = base.checked_add(length)?.min(DIRECT_SIZE) & !(huge - 1);
    let selected_end = start.checked_add(requested)?;
    (selected_end <= end).then_some((start, selected_end))
}

// The application roots do not inherit the kernel-only low MMIO alias.
// Only the actual shared probe mapping excludes application VMAs.
pub const USER_RESERVED: [ReservedRange; 1] = [ReservedRange {
    start: PROBE_START,
    end: PROBE_END,
}];
const _: () = assert!(KERNEL_PML4_SLOT == 511 && DIRECT_PML4_SLOT == 256);
const _: () = assert!(USER_END <= VMALLOC_START);
const _: () = assert!(VMALLOC_END <= GUEST_DIRECT_BASE);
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
        (address >= LINUX_SHARED_START && address < GUEST_DIRECT_BASE + LINUX_PHYSICAL_LIMIT)
            || (address >= GUEST_DIRECT_BASE + MMIO_END && address < LINUX_SHARED_END)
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
        let boot = crate::boot::BOOT_INFO;
        assert_eq!(boot.version, gflux_abi::uos::boot::BOOT_VERSION);
        assert_eq!(boot.size, 160);
        assert_eq!(boot.rtc_seconds, u64::MAX);
        assert_eq!(boot.reserved_count as usize, USER_RESERVED.len());
        let mut previous = 0;
        for range in boot.reserved[..boot.reserved_count as usize]
            .iter()
            .copied()
        {
            assert!(range.start >= previous && range.end > range.start);
            assert!(range.end <= USER_END);
            assert!(range.start.is_multiple_of(PAGE_SIZE));
            assert!(range.end.is_multiple_of(PAGE_SIZE));
            assert!(!user_range_valid(range.start, PAGE_SIZE));
            assert!(!user_range_valid(range.end - PAGE_SIZE, PAGE_SIZE));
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
        assert!(!linux_shared_address(GUEST_DIRECT_BASE + MMIO_START));
        assert!(linux_shared_address(GUEST_DIRECT_BASE + MMIO_END));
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
    /// A guest has no host VMA reservation to duplicate. Linux owns the VMA tree;
    /// The host admits only ranges that cannot replace its mappings.
    pub fn user_range_valid(address: u64, length: u64) -> bool {
        let Some(end) = address.checked_add(length) else {
            return false;
        };
        length != 0
            && address.is_multiple_of(PAGE_SIZE)
            && length.is_multiple_of(PAGE_SIZE)
            && end <= USER_END
            && USER_RESERVED
                .iter()
                .all(|range| address >= range.end || end <= range.start)
    }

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
