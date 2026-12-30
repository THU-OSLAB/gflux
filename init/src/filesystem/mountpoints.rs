//! Missing OCI mount targets on a read-only Linux image.
//!
//! The image remains the first lower layer. A second, guest-local lower layer
//! supplies empty mountpoints. Neither layer needs an overlay upper or workdir.
use super::{in_root, open_root};
use crate::{mount, syscall};
use gflux_abi::boot::control::ROOT_MOUNT;
use gflux_abi::launch::{FILE_EXPORT, Mount};
use rustix::fs::OFlags;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::{Path, PathBuf};

const POINTS: &str = "/gflux-mountpoints";

/// Resolve the deepest existing parent in the held image, including image
/// symlinks, so a placeholder lands where the guest VFS will look for it.
fn missing(root: &OwnedFd, target: &str) -> io::Result<Option<PathBuf>> {
    let path = Path::new(target);
    let mut parent = path;
    loop {
        let name = parent.to_str().unwrap();
        match in_root(root, name, OFlags::PATH) {
            Ok(_) if parent == path => return Ok(None),
            Ok(fd) => {
                let resolved = fs::read_link(format!("/proc/self/fd/{}", fd.as_raw_fd()))?;
                let relative = resolved
                    .strip_prefix(ROOT_MOUNT)
                    .map_err(io::Error::other)?;
                return Ok(Some(
                    Path::new(POINTS)
                        .join(relative)
                        .join(path.strip_prefix(parent).unwrap()),
                ));
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => {
                parent = parent.parent().ok_or(error)?;
            }
            Err(error) => return Err(error),
        }
    }
}

pub(super) fn prepare(root: OwnedFd, mounts: &[Mount]) -> io::Result<OwnedFd> {
    // A mount namespace isolates mounts, not files in the bootstrap root.
    // Each container gets its own storage for the synthetic dentries.
    let scratch_flags = libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC;
    let mut needed = false;
    for (index, entry) in mounts.iter().enumerate() {
        let target = Path::new(&entry.target);
        if mounts[..index]
            .iter()
            .any(|previous| target.starts_with(&previous.target))
        {
            continue; // The earlier mount supplies this subtree.
        }
        if let Some(stub) = missing(&root, &entry.target)? {
            if !needed {
                mount::mkdir(POINTS, 0o700)?;
                mount::mount(
                    Some(c"tmpfs"),
                    c"/gflux-mountpoints",
                    Some(c"tmpfs"),
                    scratch_flags,
                    Some(c"mode=0755"),
                )?;
                needed = true;
            }
            if entry.kind == FILE_EXPORT {
                fs::create_dir_all(stub.parent().unwrap())?;
                fs::OpenOptions::new()
                    .write(true)
                    .create(true)
                    .truncate(false)
                    .open(stub)?;
            } else {
                fs::create_dir_all(stub)?;
            }
        }
    }
    if !needed {
        return Ok(root);
    }
    mount::mount(
        None,
        c"/gflux-mountpoints",
        None,
        libc::MS_REMOUNT | libc::MS_RDONLY | scratch_flags,
        None,
    )?;
    mount::mkdir("/gflux-image", 0o700)?;
    let root_mount = syscall::string(ROOT_MOUNT)?;
    mount::mount(
        Some(&root_mount),
        c"/gflux-image",
        None,
        libc::MS_MOVE,
        None,
    )?;
    mount::mount(
        Some(c"overlay"),
        &root_mount,
        Some(c"overlay"),
        libc::MS_RDONLY | libc::MS_NODEV,
        Some(c"lowerdir=/gflux-image:/gflux-mountpoints"),
    )?;
    open_root()
}
