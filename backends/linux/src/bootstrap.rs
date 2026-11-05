//! Typed program/resource preparation inside the initialized LibOS context.
use crate::kernel::Kernel;
use gflux_abi::bootstrap::LinuxBoot;
use std::ffi::{CString, c_char};
use std::io;

pub struct Program {
    path: CString,
    _arguments: Vec<CString>,
    _environment: Vec<CString>,
    arguments: Vec<*mut c_char>,
    environment: Vec<*mut c_char>,
    mounts: Vec<(CString, CString, bool)>,
}
unsafe impl Sync for Program {}

impl Program {
    pub fn prepare(config: &LinuxBoot) -> io::Result<Self> {
        let arguments: Vec<_> = config
            .arguments
            .iter()
            .map(|value| CString::new(value.as_str()).map_err(io::Error::other))
            .collect::<Result<_, _>>()?;
        let environment: Vec<_> = config
            .environment
            .iter()
            .map(|value| CString::new(value.as_str()).map_err(io::Error::other))
            .collect::<Result<_, _>>()?;
        let mut argv: Vec<_> = arguments
            .iter()
            .map(|arg| arg.as_ptr() as *mut c_char)
            .collect();
        let mut envp: Vec<_> = environment
            .iter()
            .map(|arg| arg.as_ptr() as *mut c_char)
            .collect();
        argv.push(std::ptr::null_mut());
        envp.push(std::ptr::null_mut());
        let mut mounts = Vec::new();
        for mount in &config.mounts {
            if !mount.target.starts_with('/') || mount.target.split('/').any(|part| part == "..") {
                return Err(io::Error::other("invalid bootstrap mount target"));
            }
            mounts.push((
                CString::new(mount.source.as_str()).map_err(io::Error::other)?,
                CString::new(mount.target.as_str()).map_err(io::Error::other)?,
                mount.readonly,
            ));
        }
        Ok(Self {
            path: CString::new(config.program.as_str()).map_err(io::Error::other)?,
            _arguments: arguments,
            _environment: environment,
            arguments: argv,
            environment: envp,
            mounts,
        })
    }

    /// # Safety
    /// This is the initialized LibOS main task with a live native CPU binding.
    pub unsafe fn execute(&self, kernel: &Kernel) -> io::Result<()> {
        let roots = [
            ("devtmpfs", "/dev", "devtmpfs", ""),
            ("tmpfs", "/dev/shm", "tmpfs", "mode=1777"),
            ("proc", "/proc", "proc", ""),
            ("sysfs", "/sys", "sysfs", ""),
            ("tmpfs", "/tmp", "tmpfs", "mode=1777"),
            ("tmpfs", "/run", "tmpfs", "mode=0700"),
        ];
        for (source, target, kind, data) in roots {
            unsafe {
                mkdir(kernel, target)?;
            }
            let (source, target, kind, data) = (
                cstring(source)?,
                cstring(target)?,
                cstring(kind)?,
                cstring(data)?,
            );
            let result = unsafe {
                kernel.syscall(
                    libc::SYS_mount,
                    [
                        source.as_ptr() as usize,
                        target.as_ptr() as usize,
                        kind.as_ptr() as usize,
                        0,
                        data.as_ptr() as usize,
                        0,
                    ],
                )
            };
            if result < 0 && !(result == -(libc::EBUSY as i64) && kind.as_bytes() == b"devtmpfs") {
                return Err(io::Error::from_raw_os_error(-result as i32));
            }
        }
        for (source, target, readonly) in &self.mounts {
            unsafe {
                mkdir(kernel, target.to_str().map_err(io::Error::other)?)?;
            }
            let flags = if *readonly { libc::MS_RDONLY } else { 0 };
            let result = unsafe {
                kernel.syscall(
                    libc::SYS_mount,
                    [
                        source.as_ptr() as usize,
                        target.as_ptr() as usize,
                        c"flux_hostfs".as_ptr() as usize,
                        flags as usize,
                        0,
                        0,
                    ],
                )
            };
            checked(result)?;
        }
        unsafe {
            kernel.initialize_uaccess()?;
        }
        let result = unsafe {
            kernel.exec(
                &self.path,
                self.arguments.as_ptr() as *mut _,
                self.environment.as_ptr() as *mut _,
            )
        };
        checked(result)?;
        Ok(())
    }
}

unsafe fn mkdir(kernel: &Kernel, path: &str) -> io::Result<()> {
    let mut full = String::new();
    for part in path.split('/').filter(|part| !part.is_empty()) {
        full.push('/');
        full.push_str(part);
        let value = cstring(&full)?;
        let result = unsafe {
            kernel.syscall(
                libc::SYS_mkdirat,
                [
                    libc::AT_FDCWD as usize,
                    value.as_ptr() as usize,
                    0o755,
                    0,
                    0,
                    0,
                ],
            )
        };
        if result < 0 && result != -(libc::EEXIST as i64) {
            return Err(io::Error::from_raw_os_error(-result as i32));
        }
    }
    Ok(())
}
fn cstring(value: &str) -> io::Result<CString> {
    CString::new(value).map_err(io::Error::other)
}
fn checked(value: i64) -> io::Result<()> {
    if value < 0 {
        Err(io::Error::from_raw_os_error(-value as i32))
    } else {
        Ok(())
    }
}
