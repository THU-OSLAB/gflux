//! Mapping ownership ends only after host thread registrations and CPUs retire.
use std::io;
use std::os::fd::{AsRawFd, BorrowedFd};
use std::ptr::NonNull;

pub const PAGE_SIZE: usize = 4096;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum PageSize {
    Base,
    Huge2M,
    Huge1G,
}

impl PageSize {
    pub const fn bytes(self) -> usize {
        match self {
            Self::Base => PAGE_SIZE,
            Self::Huge2M => 2 << 20,
            Self::Huge1G => 1 << 30,
        }
    }

    fn flags(self) -> i32 {
        match self {
            Self::Base => 0,
            Self::Huge2M => libc::MAP_HUGETLB | (21 << 26) | libc::MAP_POPULATE,
            Self::Huge1G => libc::MAP_HUGETLB | (30 << 26) | libc::MAP_POPULATE,
        }
    }
}

fn rounded_length(length: usize, alignment: usize) -> io::Result<usize> {
    if length == 0 {
        return Err(invalid("empty mapping"));
    }
    length
        .checked_add(alignment - 1)
        .map(|value| value & !(alignment - 1))
        .ok_or_else(|| invalid("mapping length overflow"))
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}

/// Exclusive ownership of a mapping, with shared physical backing so host mm
/// fork COW cannot diverge from guest aliases to the same frames.
pub struct Mapping {
    address: NonNull<u8>,
    length: usize,
}

unsafe impl Send for Mapping {}

impl Mapping {
    pub fn shared(length: usize) -> io::Result<Self> {
        Self::map(None, length, PageSize::Base, None, false)
    }

    pub fn private(length: usize) -> io::Result<Self> {
        let length = rounded_length(length, PAGE_SIZE)?;
        let raw = unsafe {
            libc::mmap(
                std::ptr::null_mut(),
                length,
                libc::PROT_READ,
                libc::MAP_PRIVATE | libc::MAP_ANONYMOUS,
                -1,
                0,
            )
        };
        if raw == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        // Bootstrap hooks share writable mmap calls. Admit this mapping as
        // read-only first, then make it writable without changing its COW
        // ownership; admission metadata must remain private to each host mm.
        let mapping = Self {
            address: NonNull::new(raw.cast()).ok_or_else(|| invalid("mapping at zero"))?,
            length,
        };
        unsafe {
            mapping.protect(libc::PROT_READ | libc::PROT_WRITE)?;
        }
        Ok(mapping)
    }

    pub fn physical(address: Option<usize>, length: usize, pages: PageSize) -> io::Result<Self> {
        Self::map(address, length, pages, None, false)
    }

    pub fn shared_at(address: usize, length: usize, pages: PageSize) -> io::Result<Self> {
        Self::map(Some(address), length, pages, None, false)
    }

    pub fn stack(length: usize) -> io::Result<Self> {
        Self::map(None, length, PageSize::Base, None, true)
    }

    pub fn device(fd: BorrowedFd<'_>, length: usize) -> io::Result<Self> {
        Self::map(None, length, PageSize::Base, Some(fd), false)
    }

    fn map(
        address: Option<usize>,
        length: usize,
        pages: PageSize,
        fd: Option<BorrowedFd<'_>>,
        stack: bool,
    ) -> io::Result<Self> {
        let length = rounded_length(length, pages.bytes())?;
        if address.is_some_and(|address| {
            address == 0 || address % pages.bytes() != 0 || address.checked_add(length).is_none()
        }) {
            return Err(invalid("invalid fixed mapping"));
        }
        let mut flags = libc::MAP_SHARED | pages.flags();
        if fd.is_none() {
            flags |= libc::MAP_ANONYMOUS;
        }
        if address.is_some() {
            flags |= libc::MAP_FIXED_NOREPLACE;
        }
        if stack {
            flags |= libc::MAP_STACK;
        }
        let raw = unsafe {
            libc::mmap(
                address.unwrap_or(0) as *mut libc::c_void,
                length,
                libc::PROT_READ | libc::PROT_WRITE,
                flags,
                fd.map_or(-1, |fd| fd.as_raw_fd()),
                0,
            )
        };
        if raw == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        let mapping = Self {
            address: NonNull::new(raw.cast())
                .ok_or_else(|| invalid("mmap returned address zero"))?,
            length,
        };
        if address.is_some_and(|expected| expected != mapping.address()) {
            return Err(io::Error::other(
                "fixed mapping returned a different address",
            ));
        }
        Ok(mapping)
    }

    pub fn address(&self) -> usize {
        self.address.as_ptr() as usize
    }

    pub fn len(&self) -> usize {
        self.length
    }

    pub fn is_empty(&self) -> bool {
        false
    }

    /// # Safety
    /// The caller serializes users, retains registrations and completes
    /// translation retirement before withdrawing access to the range.
    pub unsafe fn protect(&self, protection: i32) -> io::Result<()> {
        if unsafe { libc::mprotect(self.address.as_ptr().cast(), self.length, protection) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    pub fn fully_resident(&self) -> io::Result<bool> {
        let mut pages = vec![0u8; self.length / PAGE_SIZE];
        if unsafe {
            libc::mincore(
                self.address.as_ptr().cast(),
                self.length,
                pages.as_mut_ptr(),
            )
        } != 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(pages.iter().all(|state| state & 1 != 0))
    }

    pub fn lock(&self) -> io::Result<()> {
        if unsafe { libc::mlock(self.address.as_ptr().cast(), self.length) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    pub fn into_raw(self) -> (NonNull<u8>, usize) {
        let result = (self.address, self.length);
        std::mem::forget(self);
        result
    }

    /// # Safety
    /// The range is one live mmap allocation with all host thread registrations
    /// withdrawn, and no other owner may free it.
    pub unsafe fn from_raw(address: NonNull<u8>, length: usize) -> Self {
        Self { address, length }
    }
}

impl Drop for Mapping {
    fn drop(&mut self) {
        unsafe {
            libc::munmap(self.address.as_ptr().cast(), self.length);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn host_fork_preserves_private_metadata_and_shared_physical_backing() {
        for (mapping, expected) in [
            (Mapping::private(PAGE_SIZE).unwrap(), 1),
            (Mapping::shared(PAGE_SIZE).unwrap(), 2),
        ] {
            let pointer = mapping.address() as *mut u8;
            unsafe {
                pointer.write_volatile(1);
            }
            let child = unsafe { libc::fork() };
            assert!(child >= 0);
            if child == 0 {
                unsafe {
                    pointer.write_volatile(2);
                    libc::_exit(0);
                }
            }
            let mut status = 0;
            assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
            assert_eq!(status, 0);
            assert_eq!(unsafe { pointer.read_volatile() }, expected);
        }
    }

    #[test]
    fn fixed_mapping_never_replaces_a_live_owner() {
        let mapping = Mapping::shared(1).unwrap();
        assert_eq!(mapping.len(), PAGE_SIZE);
        unsafe {
            (mapping.address() as *mut u8).write_volatile(0x5a);
        }
        assert!(Mapping::shared_at(mapping.address(), PAGE_SIZE, PageSize::Base).is_err());
        assert_eq!(
            unsafe { (mapping.address() as *const u8).read_volatile() },
            0x5a
        );
    }

    #[test]
    fn rejects_empty_overflow_and_unaligned_mappings() {
        assert!(Mapping::shared(0).is_err());
        assert!(Mapping::shared(usize::MAX).is_err());
        assert!(Mapping::shared_at(1, PAGE_SIZE, PageSize::Base).is_err());
        assert!(Mapping::shared_at(usize::MAX - 4095, 8192, PageSize::Base).is_err());
    }

    #[test]
    fn raw_ownership_can_be_returned_once() {
        let (address, length) = Mapping::shared(PAGE_SIZE).unwrap().into_raw();
        let owner = unsafe { Mapping::from_raw(address, length) };
        assert_eq!(owner.len(), PAGE_SIZE);
        assert_eq!(owner.address(), address.as_ptr() as usize);
    }
}
