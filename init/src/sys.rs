use std::ffi::{CStr, CString};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

#[repr(C)]
#[derive(Default)]
pub struct MountAttr {
    pub set: u64,
    pub clear: u64,
    pub propagation: u64,
    pub userns_fd: u64,
}

pub fn string(value: &str) -> io::Result<CString> {
    CString::new(value).map_err(io::Error::other)
}

pub fn check(value: libc::c_long, operation: &str) -> io::Result<libc::c_long> {
    if value < 0 {
        Err(io::Error::other(format!(
            "{operation}: {}",
            io::Error::last_os_error()
        )))
    } else {
        Ok(value)
    }
}

pub fn fd(value: i32, operation: &str) -> io::Result<OwnedFd> {
    check(value as _, operation)?;
    Ok(unsafe { OwnedFd::from_raw_fd(value) })
}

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
                source.map_or(std::ptr::null(), CStr::as_ptr),
                target.as_ptr(),
                kind.map_or(std::ptr::null(), CStr::as_ptr),
                flags as _,
                data.map_or(std::ptr::null(), |s| s.as_ptr().cast()),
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

/// Clone and configure a bind mount before attaching it to the held target.
/// A failure leaves the target unchanged; closing the tree retires the clone.
pub fn bind_mount(source: &CStr, target: &CStr, flags: u64) -> io::Result<()> {
    let recursive = if flags & libc::MS_REC != 0 { 0x8000 } else { 0 };
    let tree = fd(
        unsafe {
            libc::syscall(
                libc::SYS_open_tree,
                libc::AT_FDCWD,
                source.as_ptr(),
                1 | libc::O_CLOEXEC | recursive,
            )
        } as i32,
        "clone bind mount",
    )?;
    let mut attributes = MountAttr::default();
    for (flag, attribute) in [
        (libc::MS_RDONLY, 1),
        (libc::MS_NOSUID, 2),
        (libc::MS_NODEV, 4),
        (libc::MS_NOEXEC, 8),
        (libc::MS_NODIRATIME, 0x80),
    ] {
        if flags & flag != 0 {
            attributes.set |= attribute;
        } else {
            attributes.clear |= attribute;
        }
    }
    if flags & (libc::MS_NOATIME | libc::MS_RELATIME | libc::MS_STRICTATIME) != 0 {
        attributes.clear |= 0x70;
        if flags & libc::MS_NOATIME != 0 {
            attributes.set |= 0x10;
        } else if flags & libc::MS_STRICTATIME != 0 {
            attributes.set |= 0x20;
        }
    }
    check(
        unsafe {
            libc::syscall(
                libc::SYS_mount_setattr,
                tree.as_raw_fd(),
                c"".as_ptr(),
                libc::AT_EMPTY_PATH | recursive,
                &attributes,
                std::mem::size_of::<MountAttr>(),
            )
        },
        "configure bind mount",
    )?;
    let target = fd(
        unsafe { libc::open(target.as_ptr(), libc::O_PATH | libc::O_CLOEXEC) },
        "bind target",
    )?;
    check(
        unsafe {
            libc::syscall(
                libc::SYS_move_mount,
                tree.as_raw_fd(),
                c"".as_ptr(),
                target.as_raw_fd(),
                c"".as_ptr(),
                4 | 0x40,
            )
        },
        "attach bind mount",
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
