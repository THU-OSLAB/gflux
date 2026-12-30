//! Owned mmap ranges of the host process.
use std::io;
use std::os::fd::RawFd;

/// Exclusive ownership of one mapping. Drop it only after every host thread
/// that uses the range has retired.
pub struct Mapping {
    address: usize,
    length: usize,
}

impl Mapping {
    /// Map `length` bytes with the given `mmap` arguments. A nonzero `address`
    /// must come with `MAP_FIXED_NOREPLACE`, which never replaces a live mapping.
    pub fn map(
        address: usize,
        length: usize,
        protection: i32,
        flags: i32,
        fd: RawFd,
        offset: libc::off_t,
    ) -> io::Result<Self> {
        if flags & libc::MAP_FIXED != 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "MAP_FIXED is not allowed; use MAP_FIXED_NOREPLACE",
            ));
        }
        if address != 0 && flags & libc::MAP_FIXED_NOREPLACE == 0 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "nonzero mapping address requires MAP_FIXED_NOREPLACE",
            ));
        }
        // SAFETY: MAP_FIXED is rejected above and nonzero addresses require
        // MAP_FIXED_NOREPLACE, so mmap never replaces a live mapping.
        let raw = unsafe { libc::mmap(address as *mut _, length, protection, flags, fd, offset) };
        if raw == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            address: raw as usize,
            length,
        })
    }

    /// A private stack for one host thread.
    pub fn stack(length: usize) -> io::Result<Self> {
        Self::map(
            0,
            length,
            libc::PROT_READ | libc::PROT_WRITE,
            libc::MAP_PRIVATE | libc::MAP_ANONYMOUS | libc::MAP_STACK,
            -1,
            0,
        )
    }

    pub fn address(&self) -> usize {
        self.address
    }

    pub fn length(&self) -> usize {
        self.length
    }
}

impl Drop for Mapping {
    fn drop(&mut self) {
        // SAFETY: self owns the whole range and readers retired before drop.
        unsafe {
            libc::munmap(self.address as *mut _, self.length);
        }
    }
}
