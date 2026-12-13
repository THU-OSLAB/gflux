//! Minimal /dev nodes installed after the workload mounted a tmpfs there, and
//! the device nodes the OCI configuration lists.
use crate::syscall::string;
use gflux_abi::launch::DeviceNode;
use rustix::fs::{
    AtFlags, FileType, Gid, Mode, OFlags, Uid, chmodat, chownat, makedev, mknodat, symlinkat,
};
use rustix::io::Errno;
use std::io;
use std::os::fd::OwnedFd;

pub(super) fn setup(root: &OwnedFd) -> io::Result<()> {
    let directory = super::in_root(root, "/dev", OFlags::PATH | OFlags::DIRECTORY)?;
    for (name, major, minor) in [
        ("null", 1, 3),
        ("zero", 1, 5),
        ("full", 1, 7),
        ("random", 1, 8),
        ("urandom", 1, 9),
        ("tty", 5, 0),
    ] {
        let name = string(name)?;
        match mknodat(
            &directory,
            &name,
            FileType::CharacterDevice,
            Mode::from_bits_retain(0o666),
            makedev(major, minor),
        ) {
            Ok(()) | Err(Errno::EXIST) => {}
            Err(error) => return Err(error.into()),
        }
        chmodat(
            &directory,
            &name,
            Mode::from_bits_retain(0o666),
            AtFlags::empty(),
        )
        .map_err(|error| io::Error::other(format!("device permissions: {error}")))?;
    }
    for (name, target) in [("fd", "/proc/self/fd"), ("ptmx", "pts/ptmx")] {
        let target = string(target)?;
        let link = string(name)?;
        match symlinkat(&target, &directory, &link) {
            Ok(()) | Err(Errno::EXIST) => {}
            Err(error) => return Err(error.into()),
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
        let directory = super::in_root(root, parent, OFlags::PATH | OFlags::DIRECTORY)?;
        let name = string(name)?;
        let device = makedev(node.major, node.minor);
        match mknodat(
            &directory,
            &name,
            FileType::from_raw_mode(node.mode),
            Mode::from_bits_retain(node.mode & 0o7777),
            device,
        ) {
            Ok(()) => {}
            Err(Errno::EXIST) => continue,
            Err(error) => {
                return Err(io::Error::other(format!("device {}: {error}", node.path)));
            }
        }
        chownat(
            &directory,
            &name,
            Some(Uid::from_raw_unchecked(node.uid)),
            Some(Gid::from_raw_unchecked(node.gid)),
            AtFlags::SYMLINK_NOFOLLOW,
        )
        .map_err(|error| io::Error::other(format!("device owner: {error}")))?;
        // mknod applied the umask; set the requested permissions exactly.
        chmodat(
            &directory,
            &name,
            Mode::from_bits_retain(node.mode & 0o7777),
            AtFlags::empty(),
        )
        .map_err(|error| io::Error::other(format!("device permissions: {error}")))?;
    }
    Ok(())
}
