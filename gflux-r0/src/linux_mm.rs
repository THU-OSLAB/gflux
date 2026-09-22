//! The copied Linux architecture's software PTEs are not x86 hardware PTEs.
//! Read the shared tree through a bounded accessor and translate only leaves
//! whose frames belong to the instance. No guest value is used as CR3.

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

pub const SW_PRESENT: u64 = 0x001;
pub const SW_XOL: u64 = 0x004;
pub const SW_HUGE: u64 = 0x008;
pub const SW_PROTNONE: u64 = 0x010;
pub const SW_WRITE: u64 = 0x020;
pub const SW_READ: u64 = 0x040;
pub const SW_ACCESSED: u64 = 0x080;
pub const SW_DIRTY: u64 = 0x100;
pub const SW_UFFD_WP: u64 = 0x200;
pub const SW_EXEC: u64 = 0x800;
const SW_TABLE_FLAGS: u64 = SW_PRESENT | SW_WRITE | SW_READ | SW_ACCESSED | SW_DIRTY;
const SW_LEAF_FLAGS: u64 = SW_TABLE_FLAGS | SW_XOL | SW_PROTNONE | SW_UFFD_WP | SW_EXEC;

pub const HW_PRESENT: u64 = 1;
pub const HW_WRITE: u64 = 1 << 1;
pub const HW_USER: u64 = 1 << 2;
pub const HW_ACCESSED: u64 = 1 << 5;
pub const HW_DIRTY: u64 = 1 << 6;
pub const HW_HUGE: u64 = 1 << 7;
pub const HW_NX: u64 = 1 << 63;
pub const HW_ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
pub const HW_TABLE_FLAGS: u64 = HW_PRESENT | HW_WRITE | HW_USER;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum MmError {
    InvalidRange,
    InvalidTable,
    InvalidLeaf,
    WritableExecutable,
}

#[derive(Clone, Copy, Debug)]
pub struct InstanceMemory {
    pub start: u64,
    pub end: u64,
}

impl InstanceMemory {
    pub fn contains_frame(self, frame: u64) -> bool {
        frame.is_multiple_of(PAGE_SIZE)
            && frame >= self.start
            && frame
                .checked_add(PAGE_SIZE)
                .is_some_and(|end| end <= self.end)
    }
}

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

/// Return the authorized 4K hardware leaf, or zero for an absent/inaccessible
/// software PTE. Dirty tracking remains with Linux: clean writable pages are
/// projected read-only until Linux handles their first write.
pub fn read_leaf(
    memory: InstanceMemory,
    root: u64,
    address: u64,
    mut read: impl FnMut(u64) -> Option<u64>,
) -> Result<u64, MmError> {
    if !user_range_valid(address, PAGE_SIZE) {
        return Err(MmError::InvalidRange);
    }
    let mut table = root;
    for shift in [PGD_SHIFT, PUD_SHIFT, PMD_SHIFT, PAGE_SHIFT] {
        if !memory.contains_frame(table) {
            return Err(MmError::InvalidTable);
        }
        let slot = table + ((address >> shift) & INDEX_MASK) * size_of::<u64>() as u64;
        let entry = read(slot).ok_or(MmError::InvalidTable)?;
        if entry & SW_PRESENT == 0 || entry & SW_PROTNONE != 0 {
            return Ok(0);
        }
        if shift == PAGE_SHIFT || (shift == PMD_SHIFT && entry & SW_HUGE != 0) {
            let huge = shift == PMD_SHIFT;
            let flags = entry & !PAGE_MASK;
            if flags & !(SW_LEAF_FLAGS | if huge { SW_HUGE } else { 0 }) != 0 {
                return Err(MmError::InvalidLeaf);
            }
            if flags & SW_READ == 0 {
                return Ok(0);
            }
            let base = entry & PAGE_MASK;
            if huge
                && (!base.is_multiple_of(PMD_SIZE)
                    || base
                        .checked_add(PMD_SIZE)
                        .is_none_or(|end| end > memory.end))
            {
                return Err(MmError::InvalidLeaf);
            }
            let frame = base + if huge { address & (PMD_SIZE - 1) } else { 0 };
            if !memory.contains_frame(frame) {
                return Err(MmError::InvalidLeaf);
            }
            let write = flags & (SW_WRITE | SW_DIRTY | SW_UFFD_WP) == SW_WRITE | SW_DIRTY;
            let execute = flags & (SW_EXEC | SW_XOL) == SW_EXEC;
            if write && execute {
                return Err(MmError::WritableExecutable);
            }
            return Ok(frame
                | HW_PRESENT
                | HW_USER
                | if write { HW_WRITE } else { 0 }
                | if execute { 0 } else { HW_NX });
        }
        if entry & !PAGE_MASK & !SW_TABLE_FLAGS != 0 {
            return Err(MmError::InvalidTable);
        }
        table = entry & PAGE_MASK;
    }
    Err(MmError::InvalidTable)
}

#[cfg(test)]
mod tests {
    use super::*;
    const MEMORY: InstanceMemory = InstanceMemory {
        start: 128 << 20,
        end: 192 << 20,
    };
    const ROOT: u64 = MEMORY.start;
    const FRAME: u64 = MEMORY.start + 8 * PAGE_SIZE;
    const ADDRESS: u64 = IDENTITY_END;

    fn translate(leaf: u64) -> Result<u64, MmError> {
        read_leaf(MEMORY, ROOT, ADDRESS, |slot| match slot & PAGE_MASK {
            ROOT => Some((ROOT + PAGE_SIZE) | SW_TABLE_FLAGS),
            table if table == ROOT + PAGE_SIZE => Some((ROOT + 2 * PAGE_SIZE) | SW_TABLE_FLAGS),
            table if table == ROOT + 2 * PAGE_SIZE => Some((ROOT + 3 * PAGE_SIZE) | SW_TABLE_FLAGS),
            _ => Some(leaf),
        })
    }

    #[test]
    fn translates_software_permissions_not_hardware_bit_positions() {
        let leaf = FRAME | SW_PRESENT | SW_READ | SW_WRITE;
        assert_eq!(translate(leaf), Ok(FRAME | HW_PRESENT | HW_USER | HW_NX));
        assert_eq!(
            translate(leaf | SW_DIRTY),
            Ok(FRAME | HW_PRESENT | HW_USER | HW_WRITE | HW_NX)
        );
        assert_eq!(
            translate(leaf | SW_DIRTY | SW_UFFD_WP),
            Ok(FRAME | HW_PRESENT | HW_USER | HW_NX)
        );
        assert_eq!(
            translate((leaf & !SW_WRITE) | SW_EXEC),
            Ok(FRAME | HW_PRESENT | HW_USER)
        );
        assert_eq!(
            translate(leaf | SW_DIRTY | SW_EXEC),
            Err(MmError::WritableExecutable)
        );
        assert_eq!(
            translate(leaf | SW_DIRTY | SW_EXEC | SW_XOL),
            Ok(FRAME | HW_PRESENT | HW_USER | HW_WRITE | HW_NX)
        );
    }

    #[test]
    fn rejects_foreign_frames_and_tables() {
        assert_eq!(
            translate((42 << 20) | SW_PRESENT | SW_READ),
            Err(MmError::InvalidLeaf)
        );
        assert_eq!(
            read_leaf(MEMORY, 42 << 20, ADDRESS, |_| panic!(
                "must not read foreign memory"
            )),
            Err(MmError::InvalidTable)
        );
        assert_eq!(
            read_leaf(MEMORY, ROOT, ADDRESS, |_| Some((42 << 20) | SW_TABLE_FLAGS)),
            Err(MmError::InvalidTable)
        );
        assert_eq!(
            read_leaf(MEMORY, ROOT, ADDRESS, |_| Some(
                ROOT | SW_TABLE_FLAGS | SW_HUGE
            )),
            Err(MmError::InvalidTable)
        );
    }

    #[test]
    fn absent_and_protnone_do_not_authorize_an_alias() {
        assert_eq!(translate(0), Ok(0));
        assert_eq!(translate(FRAME | SW_PROTNONE), Ok(0));
        assert_eq!(translate(FRAME | SW_PRESENT | SW_READ | SW_PROTNONE), Ok(0));
        assert_eq!(translate(FRAME | SW_PRESENT | SW_WRITE), Ok(0));
    }

    #[test]
    fn accepts_only_nonoverlapping_application_intervals() {
        assert!(user_range_valid(0, PAGE_SIZE));
        assert!(user_range_valid(0x100000, PAGE_SIZE));
        assert!(user_range_valid(0, PROBE_START));
        assert!(user_range_valid(4 * 1024 * 1024, PAGE_SIZE));
        assert!(user_range_valid(PROBE_END, PAGE_SIZE));
        assert!(user_range_valid(ADDRESS, PAGE_SIZE));
        assert!(user_range_valid(USER_END - PAGE_SIZE, PAGE_SIZE));
        for (address, length) in [
            (LINUX_SHARED_START, PAGE_SIZE),
            (LINUX_SHARED_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (LINUX_SHARED_END - PAGE_SIZE, 2 * PAGE_SIZE),
            (PROBE_START, PAGE_SIZE),
            (PROBE_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (PROBE_END - PAGE_SIZE, 2 * PAGE_SIZE),
            (MMIO_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (VMALLOC_START - PAGE_SIZE, 2 * PAGE_SIZE),
            (USER_END, PAGE_SIZE),
            (u64::MAX - PAGE_SIZE + 1, PAGE_SIZE),
            (ADDRESS, 0),
            (ADDRESS + 1, PAGE_SIZE),
            (ADDRESS, PAGE_SIZE - 1),
        ] {
            assert!(!user_range_valid(address, length));
        }
    }

    #[test]
    fn expands_huge_leaf_within_owned_frames() {
        let address = ADDRESS + 7 * PAGE_SIZE;
        let result = read_leaf(MEMORY, ROOT, address, |slot| match slot & PAGE_MASK {
            ROOT => Some((ROOT + PAGE_SIZE) | SW_TABLE_FLAGS),
            table if table == ROOT + PAGE_SIZE => Some((ROOT + 2 * PAGE_SIZE) | SW_TABLE_FLAGS),
            _ => Some(MEMORY.start | SW_PRESENT | SW_READ | SW_HUGE),
        });
        assert_eq!(
            result,
            Ok((MEMORY.start + 7 * PAGE_SIZE) | HW_PRESENT | HW_USER | HW_NX)
        );
    }
}
