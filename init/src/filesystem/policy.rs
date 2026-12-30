//! Masking and read-only path policies applied on top of the mount view.
use crate::mount;
use rustix::fs::{FileType, Mode, OFlags, fstat, open};
use rustix::mount::{MountAttrFlags, MoveMountFlags, OpenTreeFlags, move_mount, open_tree};
use std::io;
use std::os::fd::OwnedFd;

/// Path protection policy applied over existing workload paths.
#[derive(Clone, Copy, Eq, PartialEq)]
pub(super) enum PathPolicy {
    /// Hide the path behind an empty read-only tmpfs (dir) or empty file.
    Masked,
    /// Remount the path read-only (recursively for directories).
    ReadOnly,
}

fn path_policy(root: &OwnedFd, path: &str, policy: PathPolicy) -> io::Result<()> {
    let fd = match super::in_root(root, path, OFlags::PATH) {
        Err(error) if error.raw_os_error() == Some(libc::ENOENT) => return Ok(()),
        result => result?,
    };
    let stat = fstat(&fd).map_err(|error| io::Error::other(format!("policy inode: {error}")))?;
    let directory = FileType::from_raw_mode(stat.st_mode).is_dir();
    let masked = policy == PathPolicy::Masked;
    if masked && directory {
        return mount::mount(
            Some(c"tmpfs"),
            &super::fd_path(&fd),
            Some(c"tmpfs"),
            libc::MS_RDONLY | libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
            Some(c"mode=000,size=4k"),
        );
    }
    let empty = if masked {
        Some(
            open(
                c"/gflux-mask-file",
                OFlags::PATH | OFlags::CLOEXEC,
                Mode::empty(),
            )
            .map_err(|error| io::Error::other(format!("mask inode: {error}")))?,
        )
    } else {
        None
    };
    let source = empty.as_ref().unwrap_or(&fd);
    let mut flags = OpenTreeFlags::OPEN_TREE_CLONE
        | OpenTreeFlags::OPEN_TREE_CLOEXEC
        | OpenTreeFlags::AT_EMPTY_PATH;
    if !masked && directory {
        flags |= OpenTreeFlags::AT_RECURSIVE;
    }
    let tree = open_tree(source, "", flags)?;
    let mut attributes = MountAttrFlags::MOUNT_ATTR_RDONLY;
    if masked {
        attributes |= MountAttrFlags::MOUNT_ATTR_NOSUID
            | MountAttrFlags::MOUNT_ATTR_NODEV
            | MountAttrFlags::MOUNT_ATTR_NOEXEC;
    }
    mount::set_attributes(&tree, attributes, MountAttrFlags::empty(), true, None)?;
    move_mount(
        &tree,
        "",
        &fd,
        "",
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH | MoveMountFlags::MOVE_MOUNT_T_EMPTY_PATH,
    )?;
    Ok(())
}

/// Apply `policy` to every existing path in `paths`.
pub(super) fn apply(root: &OwnedFd, paths: &[String], policy: PathPolicy) -> io::Result<()> {
    for path in paths {
        path_policy(root, path, policy)
            .map_err(|error| io::Error::other(format!("path policy {path}: {error}")))?;
    }
    Ok(())
}
