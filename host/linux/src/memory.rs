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
        // SAFETY: mmap consumes no fd and returns MAP_FAILED or a mapping owned by Mapping.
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

    /// # Safety
    /// No thread may use the range in a way the new protection forbids.
    pub unsafe fn protect(&self, protection: i32) -> io::Result<()> {
        // SAFETY: self owns the mapping and the caller excludes forbidden uses.
        if unsafe { libc::mprotect(self.address as *mut _, self.length, protection) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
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
