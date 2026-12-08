//! Minimal /dev nodes installed after the workload mounted a tmpfs there, and
//! the device nodes the OCI configuration lists.
use crate::syscall::{check, string};
use gflux_abi::launch::DeviceNode;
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

/// Create the OCI `linux.devices` nodes after the mounts. As in runc, an
/// existing entry is kept, so the default nodes above are not replaced.
pub(super) fn create_nodes(root: &OwnedFd, nodes: &[DeviceNode]) -> io::Result<()> {
    for node in nodes {
        let (parent, name) = node.path.rsplit_once('/').unwrap();
        let parent = if parent.is_empty() { "/" } else { parent };
        super::mounts::mkdir_tree(root, parent)?;
        let directory = super::in_root(root, parent, libc::O_PATH | libc::O_DIRECTORY)?;
        let name = string(name)?;
        let device = libc::makedev(node.major, node.minor);
        if unsafe { libc::mknodat(directory.as_raw_fd(), name.as_ptr(), node.mode, device) } != 0 {
            let error = io::Error::last_os_error();
            if error.raw_os_error() == Some(libc::EEXIST) {
                continue;
            }
            return Err(io::Error::other(format!("device {}: {error}", node.path)));
        }
        check(
            unsafe {
                libc::fchownat(
                    directory.as_raw_fd(),
                    name.as_ptr(),
                    node.uid,
                    node.gid,
                    libc::AT_SYMLINK_NOFOLLOW,
                )
            } as _,
            "device owner",
        )?;
        // mknod applied the umask; set the requested permissions exactly.
        check(
            unsafe { libc::fchmodat(directory.as_raw_fd(), name.as_ptr(), node.mode & 0o7777, 0) }
                as _,
            "device permissions",
        )?;
    }
    Ok(())
}
