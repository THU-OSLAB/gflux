//! Fixed guest RAM window shared by the host and guest page tables.
use crate::memory::{Mapping, PAGE_SIZE, PageSize};
use gflux_abi::linux::layout::PHYS_BASE;
use std::io;
use std::os::fd::{AsFd, AsRawFd, FromRawFd, OwnedFd};

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}

/// One shared memory file mapped over the guest physical address window.
pub struct Arena {
    mapping: Mapping,
}

impl Arena {
    /// Create the backing memory file and map it at `GFLUX_PHYS_BASE`.
    pub fn create(bytes: usize) -> io::Result<Self> {
        let length = bytes
            .checked_add(PAGE_SIZE - 1)
            .map(|value| value & !(PAGE_SIZE - 1))
            .filter(|&value| value != 0)
            .ok_or_else(|| invalid("invalid RAM arena size"))?;
        let raw = unsafe { libc::memfd_create(c"gflux-ram".as_ptr(), libc::MFD_CLOEXEC) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        let fd = unsafe { OwnedFd::from_raw_fd(raw) };
        if unsafe { libc::ftruncate(fd.as_raw_fd(), length as libc::off_t) } != 0 {
            return Err(io::Error::last_os_error());
        }
        let base = PHYS_BASE as usize;
        let mapping = Mapping::device_at(base, length, fd.as_fd())?;
        // The shared VMA keeps the file alive. The guest never uses its fd.
        Ok(Self { mapping })
    }

    /// Validate a boot allocation inside the existing RAM mapping.
    pub fn chunk(&self, hint: usize, bytes: usize, pages: PageSize) -> io::Result<usize> {
        let Some(offset) = hint.checked_sub(self.mapping.address()) else {
            return Err(invalid("RAM chunk precedes the arena"));
        };
        let Some(end) = offset.checked_add(bytes) else {
            return Err(invalid("RAM chunk range overflow"));
        };
        if bytes == 0 || !hint.is_multiple_of(pages.bytes()) || end > self.mapping.len() {
            return Err(invalid("RAM chunk outside the arena"));
        }
        Ok(hint)
    }
}
