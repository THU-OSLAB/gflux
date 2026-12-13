//! Mount installation used to assemble the workload's filesystem view.
use rustix::mount::MountAttrFlags;
use std::ffi::CStr;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::ptr::null;

use crate::syscall::{check, string};

pub fn mount(
    source: Option<&CStr>,
    target: &CStr,
    kind: Option<&CStr>,
    flags: u64,
    data: Option<&CStr>,
) -> io::Result<()> {
    check(
        unsafe {
            libc::mount(
                source.map_or(null(), CStr::as_ptr),
                target.as_ptr(),
                kind.map_or(null(), CStr::as_ptr),
                flags as _,
                data.map_or(null(), |s| s.as_ptr().cast()),
            )
        } as _,
        &format!(
            "mount {} from {} (type {}, flags {flags:#x})",
            target.to_string_lossy(),
            source.map_or_else(|| "none".into(), CStr::to_string_lossy),
            kind.map_or_else(|| "bind".into(), CStr::to_string_lossy),
        ),
    )?;
    Ok(())
}

pub fn mkdir(path: &str, mode: u32) -> io::Result<()> {
    let path = string(path)?;
    if unsafe { libc::mkdir(path.as_ptr(), mode) } != 0
        && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Change the attributes of the detached mount `tree`; rustix has no
/// `mount_setattr` wrapper.
pub fn set_attributes(
    tree: &OwnedFd,
    set: MountAttrFlags,
    clear: MountAttrFlags,
    recursive: bool,
) -> io::Result<()> {
    #[repr(C)]
    struct MountAttr {
        set: u64,
        clear: u64,
        propagation: u64,
        userns_fd: u64,
    }
    let attr = MountAttr {
        set: set.bits().into(),
        clear: clear.bits().into(),
        propagation: 0,
        userns_fd: 0,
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
