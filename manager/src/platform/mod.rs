//! Host platform primitives shared across the manager.
pub(crate) mod cgroup;
pub(crate) mod env;
pub(crate) mod exports;
pub(crate) mod fd;
pub(crate) mod fs;
pub(crate) mod ns;
pub(crate) mod process;
pub(crate) mod pty;
pub(crate) mod watch;

pub(crate) use fd::AsyncFdIo;
pub(crate) use watch::Watcher;
