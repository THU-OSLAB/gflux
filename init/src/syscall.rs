//! Thin wrappers over the raw syscalls init issues.
use rustix::event::PollFd;
use rustix::io::Errno;
use std::ffi::CString;
use std::io;
use std::os::fd::{FromRawFd, OwnedFd};

/// Convert a UTF-8 path or argument to a NUL-terminated C string.
pub fn string(value: &str) -> io::Result<CString> {
    CString::new(value).map_err(io::Error::other)
}

pub fn check(value: libc::c_long, operation: &str) -> io::Result<libc::c_long> {
    if value < 0 {
        Err(io::Error::other(format!(
            "{operation}: {}",
            io::Error::last_os_error()
        )))
    } else {
        Ok(value)
    }
}

/// Wrap a raw file descriptor returned by a syscall, returning an error if
/// `value` is negative.
///
/// # Safety
///
/// If `value` is non-negative, it must be an open file descriptor freshly
/// acquired by the caller with no other owner.
pub unsafe fn fd(value: i32, operation: &str) -> io::Result<OwnedFd> {
    check(value as _, operation)?;
    // SAFETY: `check` verified `value >= 0`, and the caller guarantees exclusive ownership.
    Ok(unsafe { OwnedFd::from_raw_fd(value) })
}

pub fn wait(fds: &mut [PollFd<'_>]) -> io::Result<()> {
    loop {
        match rustix::event::poll(fds, None) {
            Ok(_) => return Ok(()),
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
}
