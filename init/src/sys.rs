use std::ffi::{CStr, CString};
use std::io;
use std::os::fd::{FromRawFd, OwnedFd};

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
        "mount",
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
