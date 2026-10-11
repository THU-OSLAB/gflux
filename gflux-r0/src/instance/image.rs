//! VM-owned loaded image templates. Mutable segments are copied per instance;
//! immutable pages and seed-wide initialization proofs retain stable backing.
use crate::boot::BootArena;
use crate::mm::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, LoadSegment, PF_WRITE};
use crate::mm::layout::physical_pointer;
use core::alloc::Layout;
use core::ptr::{copy_nonoverlapping, write_bytes};

pub const MAX_SEGMENTS: usize = 32;
pub const CACHE_VA: u64 = crate::mm::layout::R3_DIRECT_BASE + 59 * 1024 * 1024;
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SharedSegment {
    pub offset: u64,
    pub bytes: u64,
    pub physical: u64,
}

pub struct ImageSeed {
    pub entry: u64,
    pub image: u64,
    pub state: u64,
    pub segments: [Option<LoadSegment>; MAX_SEGMENTS],
    pub segment_count: usize,
    pub readonly_bytes: u64,
}

impl ImageSeed {
    pub fn build(pool: &mut BootArena, source: &[u8]) -> Self {
        let elf =
            ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END).expect("invalid seed ELF");
        let image = pool.alloc(
            Layout::from_size_align(
                (LINUX_IMAGE_END - LINUX_IMAGE_START) as usize,
                2 * 1024 * 1024,
            )
            .unwrap(),
            false,
        );
        let state = pool.alloc(Layout::from_size_align(4096, 4096).unwrap(), true);
        let mut segments = [None; MAX_SEGMENTS];
        let mut readonly_bytes = 0;
        let mut segment_count = 0;
        for segment in elf.segments() {
            let bytes = (segment.memory_size + 4095) & !4095;
            let pa = image + segment.physical_address - LINUX_IMAGE_START;
            unsafe {
                write_bytes(physical_pointer::<u8>(pa), 0, bytes as usize);
                copy_nonoverlapping(
                    elf.segment_bytes(&segment).as_ptr(),
                    physical_pointer::<u8>(pa),
                    segment.file_size,
                );
            }
            if segment.flags & PF_WRITE == 0 {
                readonly_bytes += bytes;
            }
            segments[segment_count] = Some(segment);
            segment_count += 1;
        }
        Self {
            entry: elf.entry(),
            image,
            state,
            segments,
            segment_count,
            readonly_bytes,
        }
    }

    pub fn physical(&self, segment: &LoadSegment) -> u64 {
        self.image + segment.physical_address - LINUX_IMAGE_START
    }

    pub fn shared(&self, segment: &LoadSegment) -> SharedSegment {
        SharedSegment {
            offset: segment.physical_address,
            bytes: (segment.memory_size + 4095) & !4095,
            physical: self.physical(segment),
        }
    }

    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    pub fn contains(&self, address: u64, end: u64) -> bool {
        (address >= self.state && end <= self.state + 4096)
            || self.segments[..self.segment_count]
                .iter()
                .flatten()
                .any(|s| {
                    s.flags & PF_WRITE == 0
                        && address >= self.physical(s)
                        && end <= self.physical(s) + ((s.memory_size + 4095) & !4095)
                })
    }
}
