//! Mount installation used to assemble the workload's filesystem view.
use crate::syscall::{check, string};
use std::ffi::CStr;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};

pub const FSOPEN_CLOEXEC: u32 = 1;
const FSCONFIG_SET_STRING: u32 = 1;
const FSCONFIG_SET_FD: u32 = 5;
const FSCONFIG_CMD_CREATE: u32 = 6;
pub const FSMOUNT_CLOEXEC: u32 = 1;
pub const MOUNT_ATTR_NODEV: u64 = 0x4;
pub const MOVE_MOUNT_F_EMPTY_PATH: u32 = 0x4;

#[repr(C)]
#[derive(Default)]
pub struct MountAttr {
    pub set: u64,
    pub clear: u64,
    pub propagation: u64,
    pub userns_fd: u64,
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

pub fn mkdir(path: &str, mode: u32) -> io::Result<()> {
    let path = string(path)?;
    if unsafe { libc::mkdir(path.as_ptr(), mode) } != 0
        && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Create a filesystem context for `kind` with the new mount API.
pub fn fsopen(kind: &CStr, flags: u32) -> io::Result<OwnedFd> {
    let raw = unsafe {
        libc::syscall(libc::SYS_fsopen, kind.as_ptr(), flags as libc::c_long)
    };
    let fd = check(raw, &format!("fsopen {}", kind.to_string_lossy()))? as i32;
    // SAFETY: fsopen returned a new descriptor owned by this process.
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

fn fsconfig(
    context: &OwnedFd,
    command: u32,
    key: *const libc::c_char,
    value: *const libc::c_char,
    aux: libc::c_long,
    operation: &str,
) -> io::Result<()> {
    check(
        unsafe {
            libc::syscall(
                libc::SYS_fsconfig,
                context.as_raw_fd() as libc::c_long,
                command as libc::c_long,
                key,
                value,
                aux,
            )
        },
        operation,
    )?;
    Ok(())
}

pub fn fsconfig_set_string(context: &OwnedFd, key: &CStr, value: &CStr) -> io::Result<()> {
    fsconfig(
        context,
        FSCONFIG_SET_STRING,
        key.as_ptr(),
        value.as_ptr(),
        0,
        &format!(
            "fsconfig {}={}",
            key.to_string_lossy(),
            value.to_string_lossy()
        ),
    )
}

pub fn fsconfig_set_fd(context: &OwnedFd, key: &CStr, value: &OwnedFd) -> io::Result<()> {
    fsconfig(
        context,
        FSCONFIG_SET_FD,
        key.as_ptr(),
        std::ptr::null(),
        value.as_raw_fd() as libc::c_long,
        &format!("fsconfig {} fd", key.to_string_lossy()),
    )
}

pub fn fsconfig_create(context: &OwnedFd) -> io::Result<()> {
    fsconfig(
        context,
        FSCONFIG_CMD_CREATE,
        std::ptr::null(),
        std::ptr::null(),
        0,
        "fsconfig create",
    )
}

/// Materialize the configured filesystem as a detached mount.
pub fn fsmount(context: &OwnedFd, flags: u32, attributes: u64) -> io::Result<OwnedFd> {
    let raw = unsafe {
        libc::syscall(
            libc::SYS_fsmount,
            context.as_raw_fd() as libc::c_long,
            flags as libc::c_long,
            attributes as libc::c_long,
        )
    };
    let fd = check(raw, "fsmount")? as i32;
    // SAFETY: fsmount returned a new detached mount descriptor.
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

pub fn move_mount(
    from_fd: RawFd,
    from_path: &CStr,
    to_fd: RawFd,
    to_path: &CStr,
    flags: u32,
) -> io::Result<()> {
    check(
        unsafe {
            libc::syscall(
                libc::SYS_move_mount,
                from_fd as libc::c_long,
                from_path.as_ptr(),
                to_fd as libc::c_long,
                to_path.as_ptr(),
                flags as libc::c_long,
            )
        },
        &format!("move_mount {}", to_path.to_string_lossy()),
    )?;
    Ok(())
}
