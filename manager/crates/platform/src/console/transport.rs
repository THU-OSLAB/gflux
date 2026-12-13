//! Shared nonblocking fd and accept helpers for the console bridges.
use std::future::Future;
use std::io::{self, Write};
use std::os::fd::{AsFd, BorrowedFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::pin::Pin;

use rustix::fs::{OFlags, fcntl_getfl, fcntl_setfl};
use rustix::io::{Errno, read, write};
use rustix::stdio::{stderr, stdin, stdout};
use tokio::select;
use tokio::sync::Notify;
use tokio::time::{Instant, timeout_at};

use crate::fd::{AsyncFdIo, dup_cloexec};
use crate::process::OwnedChild;

pub(super) type ReadyFuture<'a> = Pin<Box<dyn Future<Output = io::Result<()>> + Send + 'a>>;

/// The manager's own standard descriptor `index` (0, 1 or 2).
pub(super) fn host_fd(index: usize) -> BorrowedFd<'static> {
    [stdin(), stdout(), stderr()][index]
}

pub(super) struct HostFd {
    index: usize,
    original: OFlags,
    switched: bool,
}

impl HostFd {
    pub(super) fn save(index: usize) -> io::Result<Self> {
        Ok(Self {
            index,
            original: fcntl_getfl(host_fd(index))?,
            switched: false,
        })
    }

    pub(super) fn nonblocking(&mut self) -> io::Result<()> {
        fcntl_setfl(host_fd(self.index), self.original | OFlags::NONBLOCK)?;
        self.switched = true;
        Ok(())
    }

    pub(super) fn restore(&mut self) -> io::Result<()> {
        if self.switched {
            fcntl_setfl(host_fd(self.index), self.original)?;
            self.switched = false;
        }
        Ok(())
    }
}

impl Drop for HostFd {
    fn drop(&mut self) {
        let _ = self.restore();
    }
}

#[derive(Default)]
pub(super) struct PendingBytes {
    bytes: Vec<u8>,
    sent: usize,
}

impl PendingBytes {
    pub(super) fn extend(&mut self, bytes: &[u8]) {
        self.bytes.extend_from_slice(bytes);
    }

    pub(super) fn remaining(&self) -> &[u8] {
        &self.bytes[self.sent..]
    }

    pub(super) fn advance(&mut self, count: usize) {
        self.sent += count;
        if self.sent == self.bytes.len() {
            self.bytes.clear();
            self.sent = 0;
        }
    }
}

pub(super) fn wait_ready(ready: &AsyncFdIo, writable: bool) -> ReadyFuture<'_> {
    Box::pin(ready.wait_ready(writable))
}

pub(super) async fn wait_any(mut futures: Vec<ReadyFuture<'_>>, notify: &Notify) -> io::Result<()> {
    futures.push(Box::pin(async {
        notify.notified().await;
        Ok(())
    }));
    let (result, _, remaining) = futures_util::future::select_all(futures).await;
    drop(remaining);
    result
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

pub(super) fn ready_fd(fd: BorrowedFd<'_>) -> io::Result<AsyncFdIo> {
    AsyncFdIo::new(dup_cloexec(fd)?)
}

pub(super) async fn accept(
    listener: &UnixListener,
    ready: &AsyncFdIo,
    child: &mut OwnedChild,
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

pub(super) async fn accept_with_hello(
    listener: &UnixListener,
    child: &mut OwnedChild,
    deadline: Instant,
    timeout_message: &'static str,
    hello: Option<u8>,
) -> io::Result<UnixStream> {
    let ready = ready_fd(listener.as_fd())?;
    let mut socket = accept(listener, &ready, child, deadline, timeout_message).await?;
    if let Some(byte) = hello {
        socket.write_all(&[byte])?;
    }
    Ok(socket)
}
