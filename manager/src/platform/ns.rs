//! Thread namespace switching and private namespace test isolation.
use std::fs::OpenOptions;
use std::io;
use std::os::fd::{AsFd, BorrowedFd};
use std::os::unix::fs::OpenOptionsExt;

use rustix::thread::{LinkNameSpaceType, move_into_link_name_space};

/// Thread-level namespace kind accepted by [`with_thread_ns`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Namespace {
    Mount,
    Network,
}

impl Namespace {
    fn proc_path(self) -> &'static str {
        match self {
            Self::Mount => "/proc/thread-self/ns/mnt",
            Self::Network => "/proc/thread-self/ns/net",
        }
    }

    fn link_type(self) -> LinkNameSpaceType {
        match self {
            Self::Mount => LinkNameSpaceType::Mount,
            Self::Network => LinkNameSpaceType::Network,
        }
    }
}

/// Run `op` with the calling thread temporarily attached to the namespace
/// referenced by `target`, restoring the original namespace on both success
/// and failure. When `op` fails, its error takes precedence over a restore error.
pub(crate) fn with_thread_ns<T>(
    target: BorrowedFd<'_>,
    ns: Namespace,
    op: impl FnOnce() -> io::Result<T>,
) -> io::Result<T> {
    let original = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(ns.proc_path())?;
    let link_type = Some(ns.link_type());
    move_into_link_name_space(target, link_type)?;
    match (op(), move_into_link_name_space(original.as_fd(), link_type)) {
        (Ok(value), Ok(())) => Ok(value),
        (Ok(_), Err(error)) => Err(error.into()),
        (Err(error), _) => Err(error),
    }
}

/// Run `test` in a forked child owning private user and requested namespaces
/// (`flags`, e.g. `libc::CLONE_NEWNET` or `libc::CLONE_NEWNS`) so namespace
/// administration needs no host privilege.
#[cfg(test)]
pub(crate) fn in_private_ns(flags: libc::c_int, test: impl FnOnce()) {
    let (uid, gid) = unsafe { (libc::geteuid(), libc::getegid()) };
    match unsafe { libc::fork() } {
        0 => {
            let passed = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                assert_eq!(unsafe { libc::unshare(libc::CLONE_NEWUSER | flags) }, 0);
                std::fs::write("/proc/self/setgroups", "deny").unwrap();
                std::fs::write("/proc/self/uid_map", format!("0 {uid} 1")).unwrap();
                std::fs::write("/proc/self/gid_map", format!("0 {gid} 1")).unwrap();
                test();
            }))
            .is_ok();
            unsafe { libc::_exit(if passed { 0 } else { 1 }) }
        }
        child => {
            assert!(child > 0, "fork failed: {}", io::Error::last_os_error());
            let mut status = 0;
            assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
            assert!(libc::WIFEXITED(status) && libc::WEXITSTATUS(status) == 0);
        }
    }
}
