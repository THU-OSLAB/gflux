//! Assemble the read-only image and the attached writable layer into the
//! workload's overlay root using directory descriptors and the new mount API.
use std::io;

use rustix::fs::{CWD, Mode, OFlags, open};
use rustix::mount::{
    FsMountFlags, FsOpenFlags, MountAttrFlags, MoveMountFlags, fsconfig_create, fsconfig_set_fd,
    fsconfig_set_string, fsmount, fsopen, move_mount,
};

use crate::filesystem::{Exports, attachments};
use crate::mount;

const LOWER: &str = "/gflux-lower";

pub(super) fn mount(exports: &Exports) -> io::Result<()> {
    mount::mkdir(LOWER, 0o700)?;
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
    assemble(&upper_dir, &work_dir)
        .map_err(|error| io::Error::other(format!("overlay root: {error}")))
}

fn assemble(upper: &str, work: &str) -> rustix::io::Result<()> {
    let directory = |path: &str| {
        open(
            path,
            OFlags::RDONLY | OFlags::DIRECTORY | OFlags::CLOEXEC,
            Mode::empty(),
        )
    };
    let context = fsopen("overlay", FsOpenFlags::FSOPEN_CLOEXEC)?;
    fsconfig_set_fd(&context, "lowerdir+", directory(LOWER)?)?;
    fsconfig_set_fd(&context, "upperdir", directory(upper)?)?;
    fsconfig_set_fd(&context, "workdir", directory(work)?)?;
    fsconfig_set_string(&context, "index", "off")?;
    fsconfig_set_string(&context, "redirect_dir", "off")?;
    fsconfig_set_string(&context, "nfs_export", "off")?;
    fsconfig_create(&context)?;
    let root = fsmount(
        &context,
        FsMountFlags::FSMOUNT_CLOEXEC,
        MountAttrFlags::MOUNT_ATTR_NODEV,
    )?;
    move_mount(
        &root,
        "",
        CWD,
        "/gflux-root",
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH,
    )
}
