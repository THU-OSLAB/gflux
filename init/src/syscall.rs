//! Thin wrappers over the raw syscalls init issues.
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
    Ok(unsafe { OwnedFd::from_raw_fd(value) })
}

/// Close an owned raw descriptor; a second call on the same variable is a no-op.
pub fn close(fd: &mut i32) {
    if *fd >= 0 {
        unsafe {
            libc::close(*fd);
        }
        *fd = -1;
    }
}

/// True when the last error is a transient poll/read result worth retrying.
pub fn retry() -> bool {
    matches!(
        io::Error::last_os_error().raw_os_error(),
        Some(libc::EINTR | libc::EAGAIN)
    )
}

pub fn event(fd: i32, events: i16) -> libc::pollfd {
    libc::pollfd {
        fd,
        events,
        revents: 0,
    }
}

pub fn wait(fds: &mut [libc::pollfd]) -> io::Result<()> {
    loop {
        if unsafe { libc::poll(fds.as_mut_ptr(), fds.len() as _, -1) } >= 0 {
            return Ok(());
        }
        if io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
            return Err(io::Error::last_os_error());
        }
    }
}

pub fn disconnected(events: i16) -> io::Result<()> {
    if events & (libc::POLLHUP | libc::POLLERR | libc::POLLNVAL) != 0 {
        Err(io::Error::other("control port disconnected"))
    } else {
        Ok(())
    }
}
