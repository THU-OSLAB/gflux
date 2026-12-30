//! Guest RAM: one memory file mapped over the guest physical address window.
use crate::memory::Mapping;
use gflux_abi::layout::PHYS_BASE;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

/// Map `bytes` of fresh shared memory at `PHYS_BASE`. The mapping keeps the
/// file alive; the guest reaches its RAM only through this window.
pub fn map(bytes: u64) -> io::Result<Mapping> {
    // SAFETY: c"gflux-ram" is a static NUL-terminated C string.
    let raw = unsafe { libc::memfd_create(c"gflux-ram".as_ptr(), libc::MFD_CLOEXEC) };
    if raw < 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: raw is the new descriptor from memfd_create; OwnedFd takes it.
    let file = unsafe { OwnedFd::from_raw_fd(raw) };
    // SAFETY: `file` is a live memfd owned by this function.
    if unsafe { libc::ftruncate(file.as_raw_fd(), bytes as libc::off_t) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Mapping::map(
        PHYS_BASE as usize,
        bytes as usize,
        libc::PROT_READ | libc::PROT_WRITE,
        libc::MAP_SHARED | libc::MAP_FIXED_NOREPLACE,
        file.as_raw_fd(),
        0,
    )
}
