//! Typed program/resource preparation inside the initialized guest context.
use crate::kernel::Kernel;
use gflux_abi::boot::LinuxBoot;
use std::ffi::{CStr, CString, c_char};
use std::io;

pub struct Program {
    path: CString,
    arguments: Vec<CString>,
    environment: Vec<CString>,
    exports: Vec<Export>,
}

struct Export {
    tag: CString,
    fd: CString,
    target: Option<CString>,
    readonly: bool,
    shared: bool,
}

impl Program {
    pub fn prepare(config: &LinuxBoot) -> io::Result<Self> {
        let arguments: Vec<_> = config
            .arguments
            .iter()
            .map(|value| cstring(value))
            .collect::<Result<_, _>>()?;
        let environment: Vec<_> = config
            .environment
            .iter()
            .map(|value| cstring(value))
            .collect::<Result<_, _>>()?;
        let mut exports = Vec::with_capacity(config.exports.len());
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
            path: cstring(&config.program)?,
            arguments,
            environment,
            exports,
        })
    }

    /// # Safety
    /// This is the initialized guest main task with a live host thread binding.
    pub unsafe fn execute(&self, kernel: &Kernel) -> io::Result<()> {
        let roots = [
            (c"devtmpfs", c"/dev", c"devtmpfs", c""),
            (c"tmpfs", c"/dev/shm", c"tmpfs", c"mode=1777"),
            (c"proc", c"/proc", c"proc", c""),
            (c"sysfs", c"/sys", c"sysfs", c""),
            (c"tmpfs", c"/tmp", c"tmpfs", c"mode=1777"),
            (c"tmpfs", c"/run", c"tmpfs", c"mode=0700"),
        ];
        for (source, target, kind, data) in roots {
            // SAFETY: caller guarantees an active guest main task context.
            unsafe { mkdir(kernel, target) }?;
            // SAFETY: static CStr literals are valid NUL-terminated strings for mount(2).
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
            if result < 0 && !(result == -(libc::EBUSY as i64) && kind == c"devtmpfs") {
                return Err(io::Error::from_raw_os_error(-result as i32));
            }
        }
        for export in &self.exports {
            // SAFETY: caller guarantees an active guest main task context.
            unsafe { register(kernel, export) }?;
            let Some(target) = &export.target else {
                continue;
            };
            // SAFETY: caller guarantees an active guest main task context.
            unsafe { mkdir(kernel, target) }?;
            let flags = if export.readonly { libc::MS_RDONLY } else { 0 };
            // SAFETY: `export.tag`, `target`, and literal fstype are NUL-terminated.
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
        let mut argv: Vec<*mut c_char> = self
            .arguments
            .iter()
            .map(|arg| arg.as_ptr().cast_mut())
            .chain(std::iter::once(std::ptr::null_mut()))
            .collect();
        let mut envp: Vec<*mut c_char> = self
            .environment
            .iter()
            .map(|arg| arg.as_ptr().cast_mut())
            .chain(std::iter::once(std::ptr::null_mut()))
            .collect();
        // SAFETY: `self.path`, `argv`, and `envp` remain live for the duration of exec.
        let result = unsafe { kernel.exec(&self.path, argv.as_mut_ptr(), envp.as_mut_ptr()) };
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
unsafe fn register(kernel: &Kernel, export: &Export) -> io::Result<()> {
    // SAFETY: static CStr literal passed to guest fsopen(2) in active guest context.
    let context = unsafe {
        kernel.syscall(
            libc::SYS_fsopen,
            [c"gflux_hostfs".as_ptr() as usize, 0, 0, 0, 0, 0],
        )
    };
    checked(context)?;
    let parameters = [
        Some((FSCONFIG_SET_STRING, c"source", export.tag.as_ptr())),
        Some((FSCONFIG_SET_STRING, c"fd", export.fd.as_ptr())),
        export
            .shared
            .then_some((FSCONFIG_SET_FLAG, c"shared", std::ptr::null())),
    ];
    let mut result = 0;
    for (command, key, value) in parameters.into_iter().flatten() {
        // SAFETY: `key` and non-null `value` are NUL-terminated for fsconfig(2).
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
    // SAFETY: `context` is the open fsopen fd created above.
    unsafe {
        kernel.syscall(libc::SYS_close, [context as usize, 0, 0, 0, 0, 0]);
    }
    checked(result)
}

unsafe fn mkdir(kernel: &Kernel, path: &CStr) -> io::Result<()> {
    let bytes = path.to_bytes();
    let mut prefix = Vec::new();
    for (i, &b) in bytes.iter().enumerate() {
        if b == b'/' && i > 0 {
            prefix.clear();
            prefix.extend_from_slice(&bytes[..i]);
            prefix.push(0);
            // SAFETY: `prefix` is NUL-terminated and live for the synchronous mkdirat(2).
            unsafe { mkdir_one(kernel, prefix.as_ptr().cast()) }?;
        }
    }
    if bytes.len() > 1 && !bytes.ends_with(b"/") {
        // SAFETY: `path` is a valid NUL-terminated CStr.
        unsafe { mkdir_one(kernel, path.as_ptr()) }?;
    }
    Ok(())
}

unsafe fn mkdir_one(kernel: &Kernel, path: *const c_char) -> io::Result<()> {
    // SAFETY: caller provides a valid NUL-terminated path in an active guest context.
    let result = unsafe {
        kernel.syscall(
            libc::SYS_mkdirat,
            [libc::AT_FDCWD as usize, path as usize, 0o755, 0, 0, 0],
        )
    };
    if result < 0 && result != -(libc::EEXIST as i64) {
        return Err(io::Error::from_raw_os_error(-result as i32));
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
