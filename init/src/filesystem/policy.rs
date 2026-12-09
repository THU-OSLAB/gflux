//! Masking and read-only path policies applied on top of the mount view.
use crate::mount::{self, MountAttr};
use crate::syscall::{self, check};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

fn path_policy(root: &OwnedFd, path: &str, masked: bool) -> io::Result<()> {
    let fd = match super::in_root(root, path, libc::O_PATH) {
        Err(error) if error.raw_os_error() == Some(libc::ENOENT) => return Ok(()),
        result => result?,
    };
    let mut stat: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(fd.as_raw_fd(), &mut stat) } as _,
        "policy inode",
    )?;
    let directory = stat.st_mode & libc::S_IFMT == libc::S_IFDIR;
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
        Some(syscall::fd(
            unsafe { libc::open(c"/gflux-mask-file".as_ptr(), libc::O_PATH | libc::O_CLOEXEC) },
            "mask inode",
        )?)
    } else {
        None
    };
    let source = empty.as_ref().unwrap_or(&fd);
    let flags =
        libc::AT_EMPTY_PATH | libc::O_CLOEXEC | 1 | if !masked && directory { 0x8000 } else { 0 };
    let tree = syscall::fd(
        check(
            unsafe { libc::syscall(libc::SYS_open_tree, source.as_raw_fd(), c"".as_ptr(), flags) },
            "clone policy mount",
        )? as _,
        "policy tree",
    )?;
    let attr = MountAttr {
        set: 1 | if masked { 2 | 4 | 8 } else { 0 },
        ..MountAttr::default()
    };
    check(
        unsafe {
            libc::syscall(
                libc::SYS_mount_setattr,
                tree.as_raw_fd(),
                c"".as_ptr(),
                libc::AT_EMPTY_PATH | 0x8000,
                &attr,
                std::mem::size_of::<MountAttr>(),
            )
        },
        "policy attributes",
    )?;
    check(
        unsafe {
            libc::syscall(
                libc::SYS_move_mount,
                tree.as_raw_fd(),
                c"".as_ptr(),
                fd.as_raw_fd(),
                c"".as_ptr(),
                4 | 0x40,
            )
        },
        "attach policy mount",
    )?;
    Ok(())
}

/// Apply one path policy class; masked paths shadow, read-only paths freeze.
pub(super) fn apply(root: &OwnedFd, paths: &[String], masked: bool) -> io::Result<()> {
    for path in paths {
        path_policy(root, path, masked)
            .map_err(|error| io::Error::other(format!("path policy {path}: {error}")))?;
    }
    Ok(())
}
