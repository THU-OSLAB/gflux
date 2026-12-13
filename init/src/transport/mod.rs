//! Transport-specific stream and control-channel implementations.
mod linux;
mod uos;

pub use linux::raw_wait;
pub use uos::{ports, stream_wait, terminal_device, terminal_wait};

use rustix::fs::{OFlags, fcntl_getfl, fcntl_setfl};
use rustix::process::{Pid, PidfdFlags, pidfd_open};
use std::io;
use std::os::fd::{BorrowedFd, OwnedFd};

pub(super) fn child_pidfd(child: i32) -> io::Result<OwnedFd> {
    let pid = Pid::from_raw(child)
        .ok_or_else(|| io::Error::other("child pidfd: invalid child process"))?;
    pidfd_open(pid, PidfdFlags::empty())
        .map_err(|error| io::Error::other(format!("child pidfd: {error}")))
}

pub(super) fn nonblocking(
    fd: BorrowedFd<'_>,
    get_operation: &str,
    set_operation: &str,
) -> io::Result<()> {
    let flags =
        fcntl_getfl(fd).map_err(|error| io::Error::other(format!("{get_operation}: {error}")))?;
    fcntl_setfl(fd, flags | OFlags::NONBLOCK)
        .map_err(|error| io::Error::other(format!("{set_operation}: {error}")))
}
