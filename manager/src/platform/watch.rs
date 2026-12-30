//! Event-driven control-directory notifications for cross-process markers.
use std::io;
use std::path::Path;

use inotify::{Inotify, WatchMask};
use rustix::io::{Errno, read};
use tokio::io::unix::AsyncFd as TokioAsyncFd;

/// Async inotify wrapper watching one or more runtime directories for marker updates.
pub(crate) struct Watcher(TokioAsyncFd<Inotify>);

impl Watcher {
    /// Create a watcher subscribed to all directories in `directories`.
    pub(crate) fn new(directories: &[&Path]) -> io::Result<Self> {
        let inotify = Inotify::init()?;
        // SAFETY: the inotify descriptor is owned by the AsyncFd for its lifetime.
        let inner = unsafe { TokioAsyncFd::register(inotify) }.map_err(io::Error::from)?;
        let mut watcher = Self(inner);
        for directory in directories {
            watcher.add(directory)?;
        }
        Ok(watcher)
    }

    /// Add `directory` to the active watch set.
    pub(crate) fn add(&mut self, directory: &Path) -> io::Result<()> {
        let mask = WatchMask::CREATE
            | WatchMask::MOVED_TO
            | WatchMask::CLOSE_WRITE
            | WatchMask::MODIFY
            | WatchMask::DELETE
            | WatchMask::MOVED_FROM
            | WatchMask::ATTRIB;
        let mut watches = self.0.get_ref().watches();
        watches.add(directory, mask)?;
        Ok(())
    }

    /// Wait until at least one watched directory changes.
    pub(crate) async fn changed(&self) -> io::Result<()> {
        loop {
            let mut guard = self.0.readable().await?;
            let result = guard.try_io(|inner| {
                let mut buffer = [0u8; 4096];
                loop {
                    match read(inner.get_ref(), &mut buffer) {
                        Ok(count) => return Ok(count > 0),
                        Err(Errno::INTR) => continue,
                        Err(Errno::AGAIN) => return Err(io::ErrorKind::WouldBlock.into()),
                        Err(error) => return Err(error.into()),
                    }
                }
            });
            match result {
                Ok(Ok(true)) => return Ok(()),
                Ok(Ok(false)) => {}
                Ok(Err(error)) => return Err(error),
                Err(_) => {}
            }
        }
    }
}
