//! Mount installation used to assemble the workload's filesystem view.
use crate::syscall::{check, string};
use std::ffi::CStr;
use std::io;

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
