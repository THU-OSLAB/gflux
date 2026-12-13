//! Async readiness and nonblocking I/O on owned descriptors.
use std::io;
use std::os::fd::{AsFd, BorrowedFd, OwnedFd};
use std::os::unix::process::CommandExt;
use std::process::Command;

use rustix::io::{Errno, FdFlags, fcntl_dupfd_cloexec, fcntl_setfd, read, write};
use tokio::io::Interest;
use tokio::io::unix::AsyncFd as TokioAsyncFd;

enum Registration {
    Poll(TokioAsyncFd<OwnedFd>),
    /// Non-pollable descriptors such as regular files are always ready.
    Direct(OwnedFd),
}

/// A registered descriptor with async readiness and nonblocking I/O helpers.
/// Pollable descriptors must already be nonblocking.
pub struct AsyncFdIo(Registration);

impl AsyncFdIo {
    /// Register `fd` with the current Tokio reactor; ownership moves into the wrapper.
    pub fn new(fd: OwnedFd) -> io::Result<Self> {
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
    /// a `try_io` operation reports WouldBlock.
    pub async fn readable(&self) -> io::Result<()> {
        if let Registration::Poll(inner) = &self.0 {
            let _ = inner.readable().await?;
        }
        Ok(())
    }

    /// Wait for readiness and consume it; for state-machine pumps that
    /// drain every ready operation nonblockingly before waiting again.
    pub async fn wait_ready(&self, write: bool) -> io::Result<()> {
        let Registration::Poll(inner) = &self.0 else {
            return Ok(());
        };
        if write {
            let mut guard = inner.writable().await?;
            guard.clear_ready();
        } else {
            let mut guard = inner.readable().await?;
            guard.clear_ready();
        }
        Ok(())
    }

    pub async fn read(&self, buf: &mut [u8]) -> io::Result<usize> {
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

    pub async fn write(&self, buf: &[u8]) -> io::Result<usize> {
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

    pub async fn write_all(&self, mut buf: &[u8]) -> io::Result<()> {
        while !buf.is_empty() {
            let count = self.write(buf).await?;
            if count == 0 {
                return Err(io::Error::from(io::ErrorKind::WriteZero));
            }
            buf = &buf[count..];
        }
        Ok(())
    }

    /// Run a nonblocking operation tied to readiness bookkeeping. A
    /// WouldBlock result clears the cached readiness so the next wait re-arms.
    pub fn try_io<R>(
        &self,
        write: bool,
        op: impl FnOnce(BorrowedFd<'_>) -> io::Result<R>,
    ) -> io::Result<R> {
        match &self.0 {
            Registration::Poll(inner) => {
                let interest = if write {
                    Interest::WRITABLE
                } else {
                    Interest::READABLE
                };
                inner.try_io(interest, |fd| op(fd.as_fd()))
            }
            Registration::Direct(fd) => op(fd.as_fd()),
        }
    }

    /// Nonblocking read for state machines; returns `WouldBlock` when not ready.
    pub fn try_read(&self, buf: &mut [u8]) -> io::Result<usize> {
        self.try_io(false, |fd| read_once(fd, buf))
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

/// Duplicate a descriptor with close-on-exec for readiness-only handles.
pub(crate) fn dup_cloexec(fd: BorrowedFd<'_>) -> io::Result<OwnedFd> {
    Ok(fcntl_dupfd_cloexec(fd, 0)?)
}

/// Install a pre-exec hook that clears close-on-exec on `fds` so the child
/// inherits them. The descriptors stay open in the parent until spawn returns.
pub fn inherit(command: &mut Command, fds: Vec<OwnedFd>) {
    // SAFETY: the closure runs in the forked child before exec and performs
    // only fcntl, which is async-signal-safe; the descriptors it names stay
    // open in the parent until spawn returns.
    unsafe {
        command.pre_exec(move || {
            for fd in &fds {
                fcntl_setfd(fd.as_fd(), FdFlags::empty())?;
            }
            Ok(())
        });
    }
}
