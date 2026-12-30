//! Map the statically linked Linux guest at its final virtual addresses.
use crate::memory::Mapping;
use gflux_abi::elf::{ElfImage, PAGE_SIZE, PF_EXECUTE, PF_WRITE};
use gflux_abi::guest_image::Exports;
use std::fs::File;
use std::io;
use std::os::fd::AsRawFd;
use std::path::Path;

type Entry = unsafe extern "C" fn() -> *const Exports;

/// Keeps the load segments alive while the host uses the guest entry points.
pub struct Image {
    _mappings: Vec<Mapping>,
}

impl Image {
    /// # Safety
    /// The file must be a trusted guest image, unchanged for its lifetime.
    /// The entry is callable only while the returned image is alive.
    pub unsafe fn open(path: &Path) -> io::Result<(Self, Entry)> {
        let file = File::open(path)?;
        let fd = file.as_raw_fd();
        let size = file.metadata()?.len() as usize;
        let source = Mapping::map(0, size, libc::PROT_READ, libc::MAP_PRIVATE, fd, 0)?;
        // SAFETY: `source` maps `size` readable bytes for the duration of ELF parsing.
        let bytes = unsafe { std::slice::from_raw_parts(source.address() as *const u8, size) };
        let elf = ElfImage::parse(bytes)
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, format!("guest ELF: {e:?}")))?;
        let mut mappings = Vec::new();
        let flags = libc::MAP_PRIVATE | libc::MAP_FIXED_NOREPLACE;
        for segment in elf.segments() {
            let address = segment.virtual_address as usize;
            let mem_size = segment.memory_size as usize;
            let file_size = segment.file_size;
            let file_pages = file_size.next_multiple_of(PAGE_SIZE as usize);
            let mut prot = libc::PROT_READ;
            if segment.flags & PF_WRITE != 0 {
                prot |= libc::PROT_WRITE;
            }
            if segment.flags & PF_EXECUTE != 0 {
                prot |= libc::PROT_EXEC;
            }
            if file_size != 0 {
                let mapping = Mapping::map(
                    address,
                    file_pages,
                    prot,
                    flags,
                    fd,
                    segment.file_offset as i64,
                )?;
                // A partial last page may contain non-loadable file data after .data.
                let tail = mem_size.min(file_pages) - file_size;
                if tail != 0 {
                    if segment.flags & PF_WRITE == 0 {
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidData,
                            "read-only guest BSS tail",
                        ));
                    }
                    // SAFETY: writable segment has `tail` mapped bytes after `file_size`.
                    unsafe { ((mapping.address() + file_size) as *mut u8).write_bytes(0, tail) };
                }
                mappings.push(mapping);
            }
            if mem_size > file_pages {
                mappings.push(Mapping::map(
                    address + file_pages,
                    mem_size - file_pages,
                    prot,
                    flags | libc::MAP_ANONYMOUS,
                    -1,
                    0,
                )?);
            }
        }
        // SAFETY: `ElfImage::parse` verified `e_entry` lies in an executable mapped segment.
        let entry = unsafe { std::mem::transmute::<usize, Entry>(elf.entry() as usize) };
        Ok((
            Self {
                _mappings: mappings,
            },
            entry,
        ))
    }
}
