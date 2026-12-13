//! Typed program/resource preparation inside the initialized guest context.
use crate::kernel::Kernel;
use gflux_abi::boot::LinuxBoot;
use std::ffi::{CString, c_char};
use std::io;

pub struct Program {
    path: CString,
    _arguments: Vec<CString>,
    _environment: Vec<CString>,
    arguments: Vec<*mut c_char>,
    environment: Vec<*mut c_char>,
    exports: Vec<Export>,
}

struct Export {
    tag: CString,
    fd: CString,
    target: Option<CString>,
    readonly: bool,
    shared: bool,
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
        let mut exports = Vec::new();
        for export in &config.exports {
            if export
                .target
                .as_ref()
                .is_some_and(|t| !t.starts_with('/') || t.split('/').any(|part| part == ".."))
            {
                return Err(io::Error::other("invalid bootstrap mount target"));
            }
            exports.push(Export {
                tag: cstring(&export.tag)?,
                fd: cstring(&export.fd.to_string())?,
                target: export.target.as_deref().map(cstring).transpose()?,
                readonly: export.readonly,
                shared: export.shared,
            });
        }
        Ok(Self {
            path: CString::new(config.program.as_str()).map_err(io::Error::other)?,
            _arguments: arguments,
            _environment: environment,
            arguments: argv,
            environment: envp,
            exports,
        })
    }

    /// # Safety
    /// This is the initialized guest main task with a live host thread binding.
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
            // SAFETY: execute is the initialized guest main task in guest context.
            unsafe { mkdir(kernel, target) }?;
            let (source, target, kind, data) = (
                cstring(source)?,
                cstring(target)?,
                cstring(kind)?,
                cstring(data)?,
            );
            // SAFETY: execute is in guest context and the CStrings stay live.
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
        for export in &self.exports {
            // SAFETY: execute is the initialized guest main task in guest context.
            unsafe { register(kernel, export) }?;
            let Some(target) = &export.target else {
                continue;
            };
            let target_path = target.to_str().map_err(io::Error::other)?;
            // SAFETY: execute is the initialized guest main task in guest context.
            unsafe { mkdir(kernel, target_path) }?;
            let flags = if export.readonly { libc::MS_RDONLY } else { 0 };
            // SAFETY: execute is in guest context; self owns tag and target CStrings.
            let result = unsafe {
                kernel.syscall(
                    libc::SYS_mount,
                    [
                        export.tag.as_ptr() as usize,
                        target.as_ptr() as usize,
                        c"gflux_hostfs".as_ptr() as usize,
                        flags as usize,
                        0,
                        0,
                    ],
                )
            };
            checked(result)?;
        }
        // SAFETY: execute is the main task; self owns path and live NUL-terminated vectors.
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

/// fsconfig(2) commands that set a flag and a string parameter.
const FSCONFIG_SET_FLAG: usize = 0;
const FSCONFIG_SET_STRING: usize = 1;

/// Register an export with the guest hostfs: its tag names the inherited
/// descriptor of a detached host mount tree. Only the bootstrap, which is a
/// guest kernel task, may bind a tag to a host descriptor.
///
/// # Safety
/// Call only from the active guest main task in guest kernel context.
unsafe fn register(kernel: &Kernel, export: &Export) -> io::Result<()> {
    // SAFETY: caller guarantees guest context and the static C string.
    let context = unsafe {
        kernel.syscall(
            libc::SYS_fsopen,
            [c"gflux_hostfs".as_ptr() as usize, 0, 0, 0, 0, 0],
        )
    };
    checked(context)?;
    let mut parameters = vec![
        (FSCONFIG_SET_STRING, c"source", export.tag.as_ptr()),
        (FSCONFIG_SET_STRING, c"fd", export.fd.as_ptr()),
    ];
    if export.shared {
        parameters.push((FSCONFIG_SET_FLAG, c"shared", std::ptr::null()));
    }
    let mut result = 0;
    for (command, key, value) in parameters {
        // SAFETY: caller guarantees guest context; context and key/value strings live.
        result = unsafe {
            kernel.syscall(
                libc::SYS_fsconfig,
                [
                    context as usize,
                    command,
                    key.as_ptr() as usize,
                    value as usize,
                    0,
                    0,
                ],
            )
        };
        if result < 0 {
            break;
        }
    }
    // SAFETY: caller guarantees guest context; context is the open fscontext.
    unsafe {
        kernel.syscall(libc::SYS_close, [context as usize, 0, 0, 0, 0, 0]);
    }
    checked(result)
}

/// # Safety
/// Call only from the active guest main task in guest kernel context.
unsafe fn mkdir(kernel: &Kernel, path: &str) -> io::Result<()> {
    let mut full = String::new();
    for part in path.split('/').filter(|part| !part.is_empty()) {
        full.push('/');
        full.push_str(part);
        let value = cstring(&full)?;
        // SAFETY: caller guarantees guest context; value is a live C string.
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
