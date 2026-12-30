//! Mount publication in the supervisor's private mount namespace.
use std::fs::{self, File};
use std::io;
use std::os::fd::OwnedFd;
use std::path::Path;

use rustix::fs::CWD;
use rustix::mount::{
    MountFlags, MountPropagationFlags as Propagation, MoveMountFlags, mount, mount_bind_recursive,
    mount_change, move_mount,
};

use crate::platform::exports::tree;

/// Attach a previously admitted tree. Its host-side mount attributes travel with it.
pub(crate) fn attach(tree: &OwnedFd, target: &Path) -> io::Result<()> {
    move_mount(
        tree,
        "",
        CWD,
        target,
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH,
    )?;
    Ok(())
}

/// Create the pod mount publisher (`publish`) and slave `view` inherited by the
/// host process. The runtime and unrelated containers retain their own mount tables.
pub(super) fn create(control: &Path, namespaces: u32) -> io::Result<OwnedFd> {
    let state = control.parent().unwrap();
    let publish = state.join("publish");
    let view = state.join("view");
    let private = namespaces & (libc::CLONE_NEWIPC | libc::CLONE_NEWUTS) as u32;
    let flags = rustix::thread::UnshareFlags::from_bits_retain(private | libc::CLONE_NEWNS as u32);
    // SAFETY: this supervisor is single-threaded and owns its filesystem context.
    unsafe { rustix::thread::unshare_unsafe(flags)? };
    mount_change("/", Propagation::REC | Propagation::PRIVATE)?;
    fs::create_dir(&publish)?;
    fs::create_dir(&view)?;
    let flags = MountFlags::NODEV | MountFlags::NOSUID | MountFlags::NOEXEC;
    mount("tmpfs", &publish, "tmpfs", flags, c"mode=0700")?;
    mount_change(&publish, Propagation::SHARED)?;
    fs::create_dir(publish.join("members"))?;
    let target = publish.join("control");
    fs::create_dir(&target)?;
    attach(&tree::detach(control, false, false)?, &target)?;
    mount_bind_recursive(&publish, &view)?;
    mount_change(&view, Propagation::REC | Propagation::DOWNSTREAM)?;
    Ok(File::open(view)?.into())
}
