//! Assemble the read-only image and the attached writable layer into the
//! workload's overlay root using directory descriptors and the new mount API.
use super::{Exports, attachments};
use crate::{mount, syscall};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

pub(super) fn mount(exports: &Exports) -> io::Result<()> {
    mount::mkdir("/gflux-lower", 0o700)?;
    exports.mount(
        "gflux-root",
        c"/gflux-lower",
        libc::MS_RDONLY | libc::MS_NODEV,
        false,
    )?;
    let upper = attachments::upper_target()?;
    let upper_dir = format!("{upper}/upper");
    let work_dir = format!("{upper}/work");
    mount::mkdir(&upper_dir, 0o700)?;
    mount::mkdir(&work_dir, 0o700)?;
    let lower_fd = open_directory("/gflux-lower")?;
    let upper_fd = open_directory(&upper_dir)?;
    let work_fd = open_directory(&work_dir)?;
    let context = mount::fsopen(c"overlay", mount::FSOPEN_CLOEXEC)?;
    mount::fsconfig_set_fd(&context, c"lowerdir+", &lower_fd)?;
    mount::fsconfig_set_fd(&context, c"upperdir", &upper_fd)?;
    mount::fsconfig_set_fd(&context, c"workdir", &work_fd)?;
    mount::fsconfig_set_string(&context, c"index", c"off")?;
    mount::fsconfig_set_string(&context, c"redirect_dir", c"off")?;
    mount::fsconfig_set_string(&context, c"nfs_export", c"off")?;
    mount::fsconfig_create(&context)?;
    let root = mount::fsmount(
        &context,
        mount::FSMOUNT_CLOEXEC,
        mount::MOUNT_ATTR_NODEV,
    )?;
    mount::move_mount(
        root.as_raw_fd(),
        c"",
        libc::AT_FDCWD,
        c"/gflux-root",
        mount::MOVE_MOUNT_F_EMPTY_PATH,
    )
}

fn open_directory(path: &str) -> io::Result<OwnedFd> {
    let path_c = syscall::string(path)?;
    let raw = unsafe {
        libc::open(
            path_c.as_ptr(),
            libc::O_RDONLY | libc::O_DIRECTORY | libc::O_CLOEXEC,
        )
    };
    let fd = syscall::fd(raw, &format!("open overlay directory {path}"))?;
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    syscall::check(
        unsafe { libc::fstat(fd.as_raw_fd(), &mut status) } as _,
        &format!("stat overlay directory {path}"),
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFDIR {
        return Err(io::Error::other(format!(
            "overlay path is not a directory: {path}"
        )));
    }
    Ok(fd)
}
