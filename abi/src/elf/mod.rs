//! Bounded ELF64 executable loading for the guest image.
//! Validation completes before any destination bytes or permissions change.
use crate::layout::{IMAGE_BASE, IMAGE_END};

const ELF_HEADER_SIZE: usize = 64;
const PROGRAM_HEADER_SIZE: usize = 56;
const MAX_PROGRAM_HEADERS: usize = 32;
const PT_LOAD: u32 = 1;
const PT_DYNAMIC: u32 = 2;
const PT_INTERP: u32 = 3;
const ET_EXEC: u16 = 2;
const EM_X86_64: u16 = 62;

/// ELF segment executable permission flag (`PF_X`).
pub const PF_EXECUTE: u32 = 1;
/// ELF segment writable permission flag (`PF_W`).
pub const PF_WRITE: u32 = 2;
/// ELF segment readable permission flag (`PF_R`).
pub const PF_READ: u32 = 4;
/// Page size used for segment mapping and alignment checks.
pub const PAGE_SIZE: u64 = 4096;

const _: () = assert!(size_of::<usize>() == size_of::<u64>());

/// One validated `PT_LOAD` segment of a guest ELF image.
#[derive(Clone, Copy, Debug)]
pub struct LoadSegment {
    pub virtual_address: u64,
    pub memory_size: u64,
    pub file_offset: usize,
    pub file_size: usize,
    pub flags: u32,
}

/// Reason a candidate guest ELF image was rejected during parsing.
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

/// Validated statically linked x86-64 guest ELF64 image.
pub struct ElfImage<'a> {
    bytes: &'a [u8],
    ph_offset: usize,
    ph_count: usize,
    entry: u64,
}

impl<'a> ElfImage<'a> {
    /// Validate a guest linked at its load addresses in the host image window.
    pub fn parse(bytes: &'a [u8]) -> Result<Self, ElfError> {
        if bytes.len() < ELF_HEADER_SIZE
            || &bytes[..7] != b"\x7fELF\x02\x01\x01"
            || u16_at(bytes, 16) != ET_EXEC
            || u16_at(bytes, 18) != EM_X86_64
            || u32_at(bytes, 20) != 1
            || u16_at(bytes, 52) != ELF_HEADER_SIZE as u16
        {
            return Err(ElfError::Header);
        }
        let ph_offset = u64_at(bytes, 32) as usize;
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
            let physical_address = u64_at(header, 24);
            let memory_end = physical_address
                .checked_add(segment.memory_size)
                .ok_or(ElfError::MemoryRange)?;
            let page_end = memory_end
                .checked_add(PAGE_SIZE - 1)
                .ok_or(ElfError::MemoryRange)?
                & !(PAGE_SIZE - 1);
            if physical_address < IMAGE_BASE || page_end > IMAGE_END {
                return Err(ElfError::MemoryRange);
            }
            if segment.flags & PF_READ == 0
                || segment.flags & !(PF_READ | PF_WRITE | PF_EXECUTE) != 0
                || segment.flags & (PF_WRITE | PF_EXECUTE) == PF_WRITE | PF_EXECUTE
            {
                return Err(ElfError::Permissions);
            }
            let alignment = u64_at(header, 48);
            if !physical_address.is_multiple_of(PAGE_SIZE)
                || !segment.virtual_address.is_multiple_of(PAGE_SIZE)
                || alignment < PAGE_SIZE
                || !alignment.is_power_of_two()
                || segment.virtual_address % alignment != segment.file_offset as u64 % alignment
            {
                return Err(ElfError::Alignment);
            }
            if segment.virtual_address != physical_address {
                return Err(ElfError::VirtualAddress);
            }
            for earlier in 0..index {
                if let Some(other) = image.segment(earlier) {
                    if other.memory_size == 0 {
                        continue;
                    }
                    let other_end = (other.virtual_address + other.memory_size + PAGE_SIZE - 1)
                        & !(PAGE_SIZE - 1);
                    if segment.virtual_address < other_end && other.virtual_address < page_end {
                        return Err(ElfError::Overlap);
                    }
                }
            }
            entry_valid |= segment.flags & PF_EXECUTE != 0
                && image.entry >= segment.virtual_address
                && image.entry - segment.virtual_address < segment.file_size as u64;
        }
        if !entry_valid {
            return Err(ElfError::Entry);
        }
        Ok(image)
    }

    /// Virtual address of the ELF entry point (`e_entry`).
    pub fn entry(&self) -> u64 {
        self.entry
    }

    /// Iterate over all non-empty validated `PT_LOAD` segments in header order.
    pub fn segments(&self) -> impl Iterator<Item = LoadSegment> + '_ {
        (0..self.ph_count)
            .filter_map(|index| self.segment(index))
            .filter(|segment| segment.memory_size != 0)
    }

    fn header(&self, index: usize) -> &[u8] {
        let offset = self.ph_offset + index * PROGRAM_HEADER_SIZE;
        &self.bytes[offset..offset + PROGRAM_HEADER_SIZE]
    }

    fn segment(&self, index: usize) -> Option<LoadSegment> {
        let header = self.header(index);
        (u32_at(header, 0) == PT_LOAD).then(|| LoadSegment {
            flags: u32_at(header, 4),
            file_offset: u64_at(header, 8) as usize,
            virtual_address: u64_at(header, 16),
            file_size: u64_at(header, 32) as usize,
            memory_size: u64_at(header, 40),
        })
    }
}

fn u16_at(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap())
}

fn u32_at(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

fn u64_at(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use std::{vec, vec::Vec};

    fn put64(bytes: &mut [u8], at: usize, value: u64) {
        bytes[at..at + 8].copy_from_slice(&value.to_le_bytes());
    }

    fn fixture() -> Vec<u8> {
        let mut bytes = vec![0_u8; 8192];
        bytes[..7].copy_from_slice(b"\x7fELF\x02\x01\x01");
        bytes[16..18].copy_from_slice(&ET_EXEC.to_le_bytes());
        bytes[18..20].copy_from_slice(&EM_X86_64.to_le_bytes());
        bytes[20..24].copy_from_slice(&1_u32.to_le_bytes());
        put64(&mut bytes, 24, IMAGE_BASE);
        put64(&mut bytes, 32, 64);
        bytes[52..54].copy_from_slice(&64_u16.to_le_bytes());
        bytes[54..56].copy_from_slice(&56_u16.to_le_bytes());
        bytes[56..58].copy_from_slice(&1_u16.to_le_bytes());
        bytes[64..68].copy_from_slice(&PT_LOAD.to_le_bytes());
        bytes[68..72].copy_from_slice(&(PF_READ | PF_EXECUTE).to_le_bytes());
        put64(&mut bytes, 72, 4096);
        put64(&mut bytes, 80, IMAGE_BASE);
        put64(&mut bytes, 88, IMAGE_BASE);
        put64(&mut bytes, 96, 16);
        put64(&mut bytes, 104, 4096);
        put64(&mut bytes, 112, 4096);
        bytes
    }

    #[test]
    fn fixed_entry_must_be_file_backed_and_in_the_image_window() {
        let mut data = fixture();
        assert_eq!(ElfImage::parse(&data).unwrap().entry(), IMAGE_BASE);
        put64(&mut data, 24, IMAGE_BASE + 16);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::Entry)));
        put64(&mut data, 88, IMAGE_END);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::MemoryRange)));
    }

    #[test]
    fn accepts_bss_and_valid_entry() {
        let data = fixture();
        let image = ElfImage::parse(&data).unwrap();
        assert_eq!(image.entry(), IMAGE_BASE);
        let segment = image.segments().next().unwrap();
        assert_eq!(segment.file_size, 16);
        assert_eq!(segment.memory_size, 4096);
    }

    #[test]
    fn rejects_writable_code_and_foreign_load_addresses() {
        let mut data = fixture();
        data[68] |= PF_WRITE as u8;
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::Permissions)));
        data = fixture();
        put64(&mut data, 88, IMAGE_BASE - 4096);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::MemoryRange)));
    }

    #[test]
    fn rejects_truncated_overflow_and_dynamic_images() {
        assert!(matches!(ElfImage::parse(&[0; 12]), Err(ElfError::Header)));
        let mut data = fixture();
        put64(&mut data, 72, u64::MAX);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::FileRange)));
        data = fixture();
        put64(&mut data, 104, u64::MAX);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::MemoryRange)));
        data = fixture();
        data[64] = PT_DYNAMIC as u8;
        assert!(matches!(
            ElfImage::parse(&data),
            Err(ElfError::DynamicImage)
        ));
    }

    #[test]
    fn rejects_zero_vma_aliases_and_overlap() {
        let mut data = fixture();
        data[56] = 2;
        let header = data[64..120].to_vec();
        data[120..176].copy_from_slice(&header);
        data[124] = (PF_READ | PF_WRITE) as u8;
        put64(&mut data, 136, 0);
        put64(&mut data, 144, IMAGE_BASE + 4096);
        assert!(matches!(
            ElfImage::parse(&data),
            Err(ElfError::VirtualAddress)
        ));
        put64(&mut data, 136, IMAGE_BASE + 8192);
        assert!(matches!(
            ElfImage::parse(&data),
            Err(ElfError::VirtualAddress)
        ));
        put64(&mut data, 136, IMAGE_BASE);
        put64(&mut data, 144, IMAGE_BASE);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::Overlap)));
    }

    #[test]
    fn entry_must_be_executable() {
        let mut data = fixture();
        put64(&mut data, 24, IMAGE_BASE + 4096);
        assert!(matches!(ElfImage::parse(&data), Err(ElfError::Entry)));
    }
}
