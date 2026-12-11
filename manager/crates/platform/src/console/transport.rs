//! Shared nonblocking fd and accept helpers for the console bridges.
use std::future::Future;
use std::io;
use std::os::fd::{AsFd, BorrowedFd, RawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::pin::Pin;

use rustix::io::{Errno, read, write};
use tokio::select;
use tokio::time::{Instant, timeout_at};

use crate::fd::{AsyncFdIo, dup_cloexec};
use crate::process::ManagedProcess;

pub(super) type ReadyFuture<'a> = Pin<Box<dyn Future<Output = io::Result<()>> + Send + 'a>>;

pub(super) fn wait_ready(ready: &AsyncFdIo, writable: bool) -> ReadyFuture<'_> {
    Box::pin(ready.wait_ready(writable))
}

pub(super) fn retry(error: &io::Error) -> bool {
    matches!(
        error.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
    )
}

pub(super) fn read_retry<F: AsFd>(fd: F, buf: &mut [u8]) -> io::Result<Option<usize>> {
    loop {
        match read(&fd, &mut *buf) {
            Ok(count) => return Ok(Some(count)),
            Err(Errno::AGAIN) => return Ok(None),
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
}

pub(super) fn write_retry<F: AsFd>(fd: F, buf: &[u8]) -> io::Result<Option<usize>> {
    loop {
        match write(&fd, buf) {
            Ok(count) => return Ok(Some(count)),
            Err(Errno::AGAIN) => return Ok(None),
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
}

pub(super) fn read_fd(fd: RawFd, buf: &mut [u8]) -> io::Result<Option<usize>> {
    // SAFETY: bridge descriptors stay open for the lifetime of the bridge.
    read_retry(unsafe { BorrowedFd::borrow_raw(fd) }, buf)
}

pub(super) fn write_fd(fd: RawFd, buf: &[u8]) -> io::Result<Option<usize>> {
    // SAFETY: bridge descriptors stay open for the lifetime of the bridge.
    write_retry(unsafe { BorrowedFd::borrow_raw(fd) }, buf)
}

pub(super) fn ready_fd(fd: BorrowedFd<'_>) -> io::Result<AsyncFdIo> {
    AsyncFdIo::new(dup_cloexec(fd)?)
}

pub(super) fn ready_raw(fd: RawFd) -> io::Result<AsyncFdIo> {
    // SAFETY: standard descriptors are open while the bridge holds them.
    ready_fd(unsafe { BorrowedFd::borrow_raw(fd) })
}

pub(super) async fn accept(
    listener: &UnixListener,
    ready: &AsyncFdIo,
    child: &mut dyn ManagedProcess,
    deadline: Instant,
    timeout_message: &'static str,
) -> io::Result<UnixStream> {
    let accepting = async {
        loop {
            ready.readable().await?;
            match ready.try_io(false, |_| listener.accept().map(|(socket, _)| socket)) {
                Ok(socket) => return Ok(socket),
                Err(error) if retry(&error) => continue,
                Err(error) => return Err(error),
            }
        }
    };
    let timed_out = || io::Error::new(io::ErrorKind::TimedOut, timeout_message);
    select! {
        result = timeout_at(deadline, accepting) => match result {
            Ok(result) => result,
            Err(_) => Err(timed_out()),
        },
        exit = child.wait_exit() => match exit {
            Ok(_) => Err(timed_out()),
            Err(error) => Err(error),
        },
    }
}
