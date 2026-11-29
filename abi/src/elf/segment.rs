//! Program-header layout and the load segments it describes.
pub(super) const PROGRAM_HEADER_SIZE: usize = 56;
pub(super) const MAX_PROGRAM_HEADERS: usize = 32;
pub(super) const PT_LOAD: u32 = 1;
pub(super) const PT_DYNAMIC: u32 = 2;
pub(super) const PT_INTERP: u32 = 3;
pub(super) const ET_EXEC: u16 = 2;
pub(super) const EM_X86_64: u16 = 62;

#[derive(Clone, Copy, Debug)]
pub struct LoadSegment {
    pub virtual_address: u64,
    pub physical_address: u64,
    pub memory_size: u64,
    pub file_offset: usize,
    pub file_size: usize,
    pub flags: u32,
}

/// Decode one PT_LOAD program header. Other header types are not segments.
pub(super) fn load_segment(header: &[u8]) -> Option<LoadSegment> {
    (u32_at(header, 0) == PT_LOAD).then(|| LoadSegment {
        flags: u32_at(header, 4),
        file_offset: u64_at(header, 8) as usize,
        virtual_address: u64_at(header, 16),
        physical_address: u64_at(header, 24),
        file_size: u64_at(header, 32) as usize,
        memory_size: u64_at(header, 40),
    })
}

pub(super) fn header_offset(program_header_offset: usize, index: usize) -> usize {
    program_header_offset + index * PROGRAM_HEADER_SIZE
}

pub(super) fn u16_at(bytes: &[u8], offset: usize) -> u16 {
    u16::from_le_bytes(bytes[offset..offset + 2].try_into().unwrap())
}

pub(super) fn u32_at(bytes: &[u8], offset: usize) -> u32 {
    u32::from_le_bytes(bytes[offset..offset + 4].try_into().unwrap())
}

pub(super) fn u64_at(bytes: &[u8], offset: usize) -> u64 {
    u64::from_le_bytes(bytes[offset..offset + 8].try_into().unwrap())
}
