//! Async readiness and nonblocking I/O on owned descriptors.
use std::io;
use std::os::fd::{AsFd, BorrowedFd, OwnedFd};
use std::os::unix::process::CommandExt;
use std::process::Command;

use rustix::io::{Errno, FdFlags, fcntl_setfd, read, write};
use tokio::io::Interest;
use tokio::io::unix::AsyncFd as TokioAsyncFd;

enum Registration {
    Poll(TokioAsyncFd<OwnedFd>),
    /// Non-pollable descriptors such as regular files are always ready.
    Direct(OwnedFd),
}

/// A registered descriptor with async readiness and nonblocking I/O helpers.
/// Pollable descriptors must already be nonblocking.
pub(crate) struct AsyncFdIo(Registration);

impl AsyncFdIo {
    /// Register `fd` with the current Tokio reactor; ownership moves into the wrapper.
    pub(crate) fn new(fd: OwnedFd) -> io::Result<Self> {
        // SAFETY: the owned descriptor stays open and unchanged for the
        // lifetime of the registration.
        match unsafe { TokioAsyncFd::register(fd) } {
            Ok(inner) => Ok(Self(Registration::Poll(inner))),
            Err(error) => {
                let (fd, error) = error.into_parts();
                if error.raw_os_error() == Some(libc::EPERM) {
                    Ok(Self(Registration::Direct(fd)))
                } else {
                    Err(error)
                }
            }
        }
    }

    fn owned(&self) -> &OwnedFd {
        match &self.0 {
            Registration::Poll(inner) => inner.get_ref(),
            Registration::Direct(fd) => fd,
        }
    }

    /// Wait until the descriptor is readable; readiness stays cached until
    /// `try_read` reports `WouldBlock`.
    pub(crate) async fn readable(&self) -> io::Result<()> {
        if let Registration::Poll(inner) = &self.0 {
            let _ = inner.readable().await?;
        }
        Ok(())
    }

    /// Read at least one byte (or EOF) once the descriptor becomes readable.
    pub(crate) async fn read(&self, buf: &mut [u8]) -> io::Result<usize> {
        let Registration::Poll(inner) = &self.0 else {
            return read_once(self.owned().as_fd(), buf);
        };
        loop {
            let mut guard = inner.readable().await?;
            // try_io clears readiness only on WouldBlock; successful partial
            // reads keep it so the next read can continue.
            if let Ok(result) = guard.try_io(|fd| read_once(fd.get_ref().as_fd(), buf)) {
                return result;
            }
        }
    }

    /// Write at least one byte once the descriptor becomes writable.
    pub(crate) async fn write(&self, buf: &[u8]) -> io::Result<usize> {
        let Registration::Poll(inner) = &self.0 else {
            return write_once(self.owned().as_fd(), buf);
        };
        loop {
            let mut guard = inner.writable().await?;
            if let Ok(result) = guard.try_io(|fd| write_once(fd.get_ref().as_fd(), buf)) {
                return result;
            }
        }
    }

    /// Write the entire slice, returning `WriteZero` if the peer stops accepting bytes.
    pub(crate) async fn write_all(&self, mut buf: &[u8]) -> io::Result<()> {
        while !buf.is_empty() {
            let count = self.write(buf).await?;
            if count == 0 {
                return Err(io::Error::from(io::ErrorKind::WriteZero));
            }
            buf = &buf[count..];
        }
        Ok(())
    }

    /// Nonblocking read for state machines; returns `WouldBlock` when not ready
    /// and clears cached readiness so the next `readable().await` re-arms.
    pub(crate) fn try_read(&self, buf: &mut [u8]) -> io::Result<usize> {
        match &self.0 {
            Registration::Poll(inner) => {
                inner.try_io(Interest::READABLE, |fd| read_once(fd.as_fd(), buf))
            }
            Registration::Direct(fd) => read_once(fd.as_fd(), buf),
        }
    }
}

impl AsFd for AsyncFdIo {
    fn as_fd(&self) -> BorrowedFd<'_> {
        self.owned().as_fd()
    }
}

fn read_once(fd: BorrowedFd<'_>, buf: &mut [u8]) -> io::Result<usize> {
    loop {
        match read(fd, &mut *buf) {
            Ok(count) => return Ok(count),
            Err(Errno::INTR) => continue,
            Err(Errno::AGAIN) => return Err(io::ErrorKind::WouldBlock.into()),
            Err(error) => return Err(error.into()),
        }
    }
}

fn write_once(fd: BorrowedFd<'_>, buf: &[u8]) -> io::Result<usize> {
    loop {
        match write(fd, buf) {
            Ok(count) => return Ok(count),
            Err(Errno::INTR) => continue,
            Err(Errno::AGAIN) => return Err(io::ErrorKind::WouldBlock.into()),
            Err(error) => return Err(error.into()),
        }
    }
}

/// Install a pre-exec hook that clears close-on-exec on `fds` so the child
/// inherits them. The descriptors stay open in the parent until spawn returns.
pub(crate) fn inherit(command: &mut Command, fds: Vec<OwnedFd>) {
    // SAFETY: the pre-exec closure calls only async-signal-safe `fcntl(F_SETFD)`.
    unsafe {
        command.pre_exec(move || {
            for fd in &fds {
                fcntl_setfd(fd.as_fd(), FdFlags::empty())?;
            }
            Ok(())
        });
    }
}
