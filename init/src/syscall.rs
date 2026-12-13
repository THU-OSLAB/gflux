//! Thin wrappers over the raw syscalls init issues.
use rustix::event::{PollFd, PollFlags};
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

pub fn fd(value: i32, operation: &str) -> io::Result<OwnedFd> {
    check(value as _, operation)?;
    // SAFETY: value is a non-negative descriptor returned by a syscall that
    // transfers ownership of a new descriptor to the caller.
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

pub fn disconnected(events: PollFlags) -> io::Result<()> {
    if events.intersects(PollFlags::HUP | PollFlags::ERR | PollFlags::NVAL) {
        Err(io::Error::other("control port disconnected"))
    } else {
        Ok(())
    }
}
