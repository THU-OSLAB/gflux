//! Bounded ELF64 executable loading for both guest image layouts.
//! Validation completes before any destination bytes or permissions change.
mod segment;

pub use segment::LoadSegment;
use segment::{
    EM_X86_64, ET_EXEC, MAX_PROGRAM_HEADERS, PROGRAM_HEADER_SIZE, PT_DYNAMIC, PT_INTERP,
    header_offset, load_segment, u16_at, u32_at, u64_at,
};

const ELF_HEADER_SIZE: usize = 64;
pub const LINUX_DIRECT_BASE: u64 = 0x7000_0000_0000;
pub const PF_EXECUTE: u32 = 1;
pub const PF_WRITE: u32 = 2;
pub const PF_READ: u32 = 4;
pub const PAGE_SIZE: u64 = 4096;
pub const LINUX_IMAGE_START: u64 = 64 * 1024 * 1024;
pub const LINUX_IMAGE_END: u64 = 128 * 1024 * 1024;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum ElfError {
    Header,
    ProgramHeaders,
    DynamicImage,
    FileRange,
    MemoryRange,
    Permissions,
    Alignment,
    VirtualAddress,
    Overlap,
    Entry,
}

pub struct ElfImage<'a> {
    bytes: &'a [u8],
    ph_offset: usize,
    ph_count: usize,
    entry: u64,
}

impl<'a> ElfImage<'a> {
    /// Ordinary segments use the guest direct-map bias over a physical arena. Linux's
    /// zero-VMA per-CPU template is copied to its nonzero physical load address;
    /// the GS bias selects it, without creating a user mapping at address zero.
    pub fn parse(bytes: &'a [u8], arena_start: u64, arena_end: u64) -> Result<Self, ElfError> {
        Self::parse_loads(bytes, arena_start, arena_end, LINUX_DIRECT_BASE)
    }

    /// The Linux host maps the guest directly at its linked addresses.
    pub fn parse_fixed(bytes: &'a [u8]) -> Result<Self, ElfError> {
        use crate::linux::layout::{IMAGE_BASE, IMAGE_END};
        Self::parse_loads(bytes, IMAGE_BASE, IMAGE_END, 0)
    }

    fn parse_loads(
        bytes: &'a [u8],
        arena_start: u64,
        arena_end: u64,
        bias: u64,
    ) -> Result<Self, ElfError> {
        if bytes.len() < ELF_HEADER_SIZE
            || &bytes[..7] != b"\x7fELF\x02\x01\x01"
            || u16_at(bytes, 16) != ET_EXEC
            || u16_at(bytes, 18) != EM_X86_64
            || u32_at(bytes, 20) != 1
            || u16_at(bytes, 52) != ELF_HEADER_SIZE as u16
        {
            return Err(ElfError::Header);
        }
        let ph_offset = usize::try_from(u64_at(bytes, 32)).map_err(|_| ElfError::ProgramHeaders)?;
        let ph_count = usize::from(u16_at(bytes, 56));
        if u16_at(bytes, 54) != PROGRAM_HEADER_SIZE as u16
            || ph_count == 0
            || ph_count > MAX_PROGRAM_HEADERS
            || ph_offset
                .checked_add(ph_count * PROGRAM_HEADER_SIZE)
                .is_none_or(|end| end > bytes.len())
        {
            return Err(ElfError::ProgramHeaders);
        }
        let image = Self {
            bytes,
            ph_offset,
            ph_count,
            entry: u64_at(bytes, 24),
        };
        let mut entry_valid = false;
        for index in 0..ph_count {
            let header = image.header(index);
            if matches!(u32_at(header, 0), PT_DYNAMIC | PT_INTERP) {
                return Err(ElfError::DynamicImage);
            }
            if u64_at(header, 8) > usize::MAX as u64 || u64_at(header, 32) > usize::MAX as u64 {
                return Err(ElfError::FileRange);
            }
            let Some(segment) = image.segment(index) else {
                continue;
            };
            if segment.memory_size == 0 {
                if segment.file_size != 0 {
                    return Err(ElfError::FileRange);
                }
                continue;
            }
            let file_end = segment
                .file_offset
                .checked_add(segment.file_size)
                .ok_or(ElfError::FileRange)?;
            if file_end > bytes.len() || segment.file_size as u64 > segment.memory_size {
                return Err(ElfError::FileRange);
            }
            let memory_end = segment
                .physical_address
                .checked_add(segment.memory_size)
                .ok_or(ElfError::MemoryRange)?;
            let page_end = memory_end
                .checked_add(PAGE_SIZE - 1)
                .ok_or(ElfError::MemoryRange)?
                & !(PAGE_SIZE - 1);
            if segment.physical_address < arena_start
                || page_end > arena_end
                || arena_start >= arena_end
            {
                return Err(ElfError::MemoryRange);
            }
            if segment.flags & PF_READ == 0
                || segment.flags & !(PF_READ | PF_WRITE | PF_EXECUTE) != 0
                || segment.flags & (PF_WRITE | PF_EXECUTE) == PF_WRITE | PF_EXECUTE
            {
                return Err(ElfError::Permissions);
            }
            let alignment = u64_at(header, 48);
            if !segment.physical_address.is_multiple_of(PAGE_SIZE)
                || !segment.virtual_address.is_multiple_of(PAGE_SIZE)
                || alignment < PAGE_SIZE
                || !alignment.is_power_of_two()
                || segment.virtual_address % alignment != segment.file_offset as u64 % alignment
            {
                return Err(ElfError::Alignment);
            }
            let mapped_start = bias
                .checked_add(segment.physical_address)
                .ok_or(ElfError::VirtualAddress)?;
            let mapped_end = bias
                .checked_add(memory_end)
                .filter(|end| *end <= 1 << 47)
                .ok_or(ElfError::VirtualAddress)?;
            if segment.virtual_address != mapped_start
                && !(bias != 0
                    && segment.virtual_address == 0
                    && segment.flags == PF_READ | PF_WRITE)
            {
                return Err(ElfError::VirtualAddress);
            }
            for earlier in 0..index {
                if let Some(other) = image.segment(earlier) {
                    if other.memory_size == 0 {
                        continue;
                    }
                    let other_end = (other.physical_address + other.memory_size + PAGE_SIZE - 1)
                        & !(PAGE_SIZE - 1);
                    if segment.physical_address < other_end && other.physical_address < page_end {
                        return Err(ElfError::Overlap);
                    }
                }
            }
            entry_valid |= segment.flags & PF_EXECUTE != 0
                && segment.virtual_address == mapped_start
                && image.entry >= segment.virtual_address
                && image.entry < mapped_end
                && (bias != 0 || image.entry - mapped_start < segment.file_size as u64);
        }
        if !entry_valid {
            return Err(ElfError::Entry);
        }
        Ok(image)
    }

    pub fn entry(&self) -> u64 {
        self.entry
    }

    pub fn segments(&self) -> impl Iterator<Item = LoadSegment> + '_ {
        (0..self.ph_count)
            .filter_map(|index| self.segment(index))
            .filter(|segment| segment.memory_size != 0)
    }

    pub fn segment_bytes(&self, segment: &LoadSegment) -> &'a [u8] {
        &self.bytes[segment.file_offset..segment.file_offset + segment.file_size]
    }

    fn header(&self, index: usize) -> &[u8] {
        let offset = header_offset(self.ph_offset, index);
        &self.bytes[offset..offset + PROGRAM_HEADER_SIZE]
    }

    fn segment(&self, index: usize) -> Option<LoadSegment> {
        load_segment(self.header(index))
    }
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::segment::PT_LOAD;
    use super::*;
    use std::{vec, vec::Vec};
    const BASE: u64 = 64 * 1024 * 1024;
    const LIMIT: u64 = 128 * 1024 * 1024;
    fn put64(bytes: &mut [u8], at: usize, value: u64) {
        bytes[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }

    fn fixture() -> Vec<u8> {
        let mut bytes = vec![0_u8; 8192];
        bytes[..7].copy_from_slice(b"\x7fELF\x02\x01\x01");
        bytes[16..18].copy_from_slice(&2_u16.to_le_bytes());
        bytes[18..20].copy_from_slice(&62_u16.to_le_bytes());
        bytes[20..24].copy_from_slice(&1_u32.to_le_bytes());
        put64(&mut bytes, 24, LINUX_DIRECT_BASE + BASE);
        put64(&mut bytes, 32, 64);
        bytes[52..54].copy_from_slice(&64_u16.to_le_bytes());
        bytes[54..56].copy_from_slice(&56_u16.to_le_bytes());
        bytes[56..58].copy_from_slice(&1_u16.to_le_bytes());
        bytes[64..68].copy_from_slice(&PT_LOAD.to_le_bytes());
        bytes[68..72].copy_from_slice(&(PF_READ | PF_EXECUTE).to_le_bytes());
        put64(&mut bytes, 72, 4096);
        put64(&mut bytes, 80, LINUX_DIRECT_BASE + BASE);
        put64(&mut bytes, 88, BASE);
        put64(&mut bytes, 96, 16);
        put64(&mut bytes, 104, 4096);
        put64(&mut bytes, 112, 4096);
        bytes
    }

    #[test]
    fn fixed_entry_must_be_file_backed_and_in_the_image_window() {
        use crate::linux::layout::IMAGE_BASE;
        let mut data = fixture();
        for at in [24, 80, 88] {
            put64(&mut data, at, IMAGE_BASE);
        }
        assert_eq!(ElfImage::parse_fixed(&data).unwrap().entry(), IMAGE_BASE);
        put64(&mut data, 24, IMAGE_BASE + 16);
        assert!(matches!(ElfImage::parse_fixed(&data), Err(ElfError::Entry)));
        put64(&mut data, 88, BASE);
        assert!(matches!(
            ElfImage::parse_fixed(&data),
            Err(ElfError::MemoryRange)
        ));
    }

    #[test]
    fn accepts_bss_and_valid_entry() {
        let data = fixture();
        let image = ElfImage::parse(&data, BASE, LIMIT).unwrap();
        assert_eq!(image.entry(), LINUX_DIRECT_BASE + BASE);
        let segment = image.segments().next().unwrap();
        assert_eq!(image.segment_bytes(&segment).len(), 16);
        assert_eq!(segment.memory_size, 4096);
    }

    #[test]
    fn rejects_writable_code_and_foreign_load_addresses() {
        let mut data = fixture();
        data[68] |= PF_WRITE as u8;
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::Permissions)
        ));
        data = fixture();
        put64(&mut data, 88, BASE - 4096);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::MemoryRange)
        ));
    }

    #[test]
    fn rejects_truncated_overflow_and_dynamic_images() {
        assert!(matches!(
            ElfImage::parse(&[0; 12], BASE, LIMIT),
            Err(ElfError::Header)
        ));
        let mut data = fixture();
        put64(&mut data, 72, u64::MAX);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::FileRange)
        ));
        data = fixture();
        put64(&mut data, 104, u64::MAX);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::MemoryRange)
        ));
        data = fixture();
        data[64] = PT_DYNAMIC as u8;
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::DynamicImage)
        ));
    }

    #[test]
    fn accepts_zero_vma_percpu_but_rejects_aliases_and_overlap() {
        let mut data = fixture();
        data[56] = 2;
        let header = data[64..120].to_vec();
        data[120..176].copy_from_slice(&header);
        data[124] = (PF_READ | PF_WRITE) as u8;
        put64(&mut data, 136, 0);
        put64(&mut data, 144, BASE + 4096);
        assert!(ElfImage::parse(&data, BASE, LIMIT).is_ok());
        put64(&mut data, 136, BASE + 8192);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::VirtualAddress)
        ));
        put64(&mut data, 136, 0);
        put64(&mut data, 144, BASE);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::Overlap)
        ));
    }

    #[test]
    fn entry_must_be_executable() {
        let mut data = fixture();
        put64(&mut data, 24, LINUX_DIRECT_BASE + BASE + 4096);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::Entry)
        ));
    }

    #[test]
    fn rejects_old_identity_image_and_keeps_physical_backing_distinct() {
        let mut data = fixture();
        let image = ElfImage::parse(&data, BASE, LIMIT).unwrap();
        let segment = image.segments().next().unwrap();
        assert_eq!(segment.physical_address, BASE);
        assert_eq!(segment.virtual_address, LINUX_DIRECT_BASE + BASE);
        put64(&mut data, 80, BASE);
        put64(&mut data, 24, BASE);
        assert!(matches!(
            ElfImage::parse(&data, BASE, LIMIT),
            Err(ElfError::VirtualAddress)
        ));
    }
}
