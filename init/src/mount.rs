//! Mount installation used to assemble the workload's filesystem view.
use rustix::fs::{Mode, mkdir as make_dir};
use rustix::io::Errno;
use rustix::mount::MountAttrFlags;
use std::ffi::CStr;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

use crate::syscall::check;

pub fn mount(
    source: Option<&CStr>,
    target: &CStr,
    kind: Option<&CStr>,
    flags: u64,
    data: Option<&CStr>,
) -> io::Result<()> {
    let operation = || {
        format!(
            "mount {} from {} (type {}, flags {flags:#x})",
            target.to_string_lossy(),
            source.map_or_else(|| "none".into(), CStr::to_string_lossy),
            kind.map_or_else(|| "bind".into(), CStr::to_string_lossy),
        )
    };
    let flags_arg = match u32::try_from(flags) {
        Ok(flags) => flags,
        Err(_) => {
            return Err(io::Error::other(format!(
                "{}: {}",
                operation(),
                rustix::io::Errno::INVAL
            )));
        }
    };
    rustix::mount::mount(
        source.unwrap_or(c""),
        target,
        kind.unwrap_or(c""),
        rustix::mount::MountFlags::from_bits_retain(flags_arg),
        data,
    )
    .map_err(|error| io::Error::other(format!("{}: {error}", operation())))
}

pub fn mkdir(path: &str, mode: u32) -> io::Result<()> {
    match make_dir(path, Mode::from_bits_retain(mode)) {
        Ok(()) | Err(Errno::EXIST) => Ok(()),
        Err(error) => Err(error.into()),
    }
}

/// Change the attributes of the detached mount `tree`; rustix has no
/// `mount_setattr` wrapper.
pub fn set_attributes(
    tree: &OwnedFd,
    set: MountAttrFlags,
    clear: MountAttrFlags,
    recursive: bool,
    userns: Option<&std::fs::File>,
) -> io::Result<()> {
    #[repr(C)]
    struct MountAttr {
        set: u64,
        clear: u64,
        propagation: u64,
        userns_fd: u64,
    }
    let attr = MountAttr {
        set: u64::from(set.bits())
            | if userns.is_some() {
                libc::MOUNT_ATTR_IDMAP
            } else {
                0
            },
        clear: clear.bits().into(),
        propagation: 0,
        userns_fd: userns.map_or(0, |f| f.as_raw_fd() as u64),
    };
    let flags = libc::AT_EMPTY_PATH | if recursive { libc::AT_RECURSIVE } else { 0 };
    // SAFETY: attr has the layout and size of the kernel's struct mount_attr.
    check(
        unsafe {
            libc::syscall(
                libc::SYS_mount_setattr,
                tree.as_raw_fd(),
                c"".as_ptr(),
                flags,
                &attr,
                std::mem::size_of::<MountAttr>(),
            )
        },
        "mount_setattr",
    )?;
    Ok(())
}
