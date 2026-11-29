//! Minimal /dev nodes installed after the workload mounted a tmpfs there.
use crate::syscall::{check, string};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

pub(super) fn setup(root: &OwnedFd) -> io::Result<()> {
    let directory = super::in_root(root, "/dev", libc::O_PATH | libc::O_DIRECTORY)?;
    for (name, major, minor) in [
        ("null", 1, 3),
        ("zero", 1, 5),
        ("full", 1, 7),
        ("random", 1, 8),
        ("urandom", 1, 9),
        ("tty", 5, 0),
    ] {
        let name = string(name)?;
        if unsafe {
            libc::mknodat(
                directory.as_raw_fd(),
                name.as_ptr(),
                libc::S_IFCHR | 0o666,
                libc::makedev(major, minor),
            )
        } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
        check(
            unsafe { libc::fchmodat(directory.as_raw_fd(), name.as_ptr(), 0o666, 0) } as _,
            "device permissions",
        )?;
    }
    for (name, target) in [("fd", "/proc/self/fd"), ("ptmx", "pts/ptmx")] {
        if unsafe {
            libc::symlinkat(
                string(target)?.as_ptr(),
                directory.as_raw_fd(),
                string(name)?.as_ptr(),
            )
        } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}
