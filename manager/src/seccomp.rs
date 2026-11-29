//! Compile OCI syscall policies with libseccomp. Only the guest child loads the filter.
use gflux_abi::launch::MAX_SECCOMP_INSNS;
use libloading::Library;
use serde::Deserialize;
use std::ffi::{CStr, CString, c_char, c_int, c_uint, c_void};
use std::fs::File;
use std::io::{self, Read, Seek};
use std::os::fd::{AsRawFd, FromRawFd};
use std::ptr::NonNull;

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(crate) struct Policy {
    default_action: String,
    default_errno_ret: Option<u16>,
    #[serde(default)]
    architectures: Vec<String>,
    #[serde(default)]
    syscalls: Vec<Rule>,
    #[serde(default)]
    flags: Vec<String>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Rule {
    names: Vec<String>,
    action: String,
    errno_ret: Option<u16>,
    #[serde(default)]
    args: Vec<Argument>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
struct Argument {
    index: u32,
    value: u64,
    #[serde(default)]
    value_two: u64,
    op: String,
}

/// Layout of libseccomp's scmp_arg_cmp.
#[repr(C)]
struct Comparison {
    arg: c_uint,
    op: c_int,
    first: u64,
    second: u64,
}

fn action(name: &str, data: Option<u16>) -> io::Result<u32> {
    match (name, data) {
        ("SCMP_ACT_ALLOW", None) => Ok(0x7fff0000),
        ("SCMP_ACT_KILL" | "SCMP_ACT_KILL_THREAD", None) => Ok(0),
        ("SCMP_ACT_KILL_PROCESS", None) => Ok(0x80000000),
        ("SCMP_ACT_LOG", None) => Ok(0x7ffc0000),
        ("SCMP_ACT_TRAP", None) => Ok(0x00030000),
        ("SCMP_ACT_ERRNO", n) => Ok(0x00050000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        ("SCMP_ACT_TRACE", n) => Ok(0x7ff00000 | u32::from(n.unwrap_or(libc::EPERM as u16))),
        _ => Err(io::Error::other(format!(
            "unsupported seccomp action or data for {name}"
        ))),
    }
}

impl Argument {
    fn comparison(&self) -> io::Result<Comparison> {
        if self.index >= 6 {
            return Err(io::Error::other("seccomp argument index exceeds five"));
        }
        let op = match self.op.as_str() {
            "SCMP_CMP_NE" => 1,
            "SCMP_CMP_LT" => 2,
            "SCMP_CMP_LE" => 3,
            "SCMP_CMP_EQ" => 4,
            "SCMP_CMP_GE" => 5,
            "SCMP_CMP_GT" => 6,
            "SCMP_CMP_MASKED_EQ" => 7,
            other => {
                return Err(io::Error::other(format!(
                    "unsupported seccomp comparison {other}"
                )));
            }
        };
        Ok(Comparison {
            arg: self.index,
            op,
            first: self.value,
            second: self.value_two,
        })
    }
}

type Ctx = *mut c_void;
struct Filter<'a> {
    ptr: NonNull<c_void>,
    release: libloading::Symbol<'a, unsafe extern "C" fn(Ctx)>,
}
impl Drop for Filter<'_> {
    fn drop(&mut self) {
        unsafe { (self.release)(self.ptr.as_ptr()) }
    }
}

fn checked(rc: c_int, operation: &str) -> io::Result<()> {
    if rc < 0 {
        Err(io::Error::other(format!(
            "{operation}: {}",
            io::Error::from_raw_os_error(-rc)
        )))
    } else {
        Ok(())
    }
}

impl Policy {
    pub(crate) fn compile(&self) -> io::Result<Vec<u64>> {
        if !self.flags.is_empty() {
            return Err(io::Error::other("unsupported seccomp filter flags"));
        }
        let default = action(&self.default_action, self.default_errno_ret)?;
        // SAFETY: these symbols use libseccomp's stable C ABI. The library
        // outlives the filter context, its destructor and every borrowed symbol.
        let lib = unsafe { Library::new("libseccomp.so.2") }.map_err(io::Error::other)?;
        unsafe fn symbol<T: Copy>(lib: &Library, name: &CStr) -> io::Result<T> {
            unsafe { lib.get::<T>(name.to_bytes_with_nul()) }
                .map(|s| *s)
                .map_err(io::Error::other)
        }
        unsafe {
            let native_arch: unsafe extern "C" fn() -> u32 = symbol(&lib, c"seccomp_arch_native")?;
            if native_arch() != 0xc000003e {
                return Err(io::Error::other(
                    "seccomp compilation requires the x86-64 syscall ABI",
                ));
            }
            let init: unsafe extern "C" fn(u32) -> Ctx = symbol(&lib, c"seccomp_init")?;
            let release = lib.get(b"seccomp_release\0").map_err(io::Error::other)?;
            let add_arch: unsafe extern "C" fn(Ctx, u32) -> c_int =
                symbol(&lib, c"seccomp_arch_add")?;
            let resolve: unsafe extern "C" fn(*const c_char) -> c_int =
                symbol(&lib, c"seccomp_syscall_resolve_name")?;
            let add: unsafe extern "C" fn(Ctx, u32, c_int, c_uint, *const Comparison) -> c_int =
                symbol(&lib, c"seccomp_rule_add_array")?;
            let export: unsafe extern "C" fn(Ctx, c_int) -> c_int =
                symbol(&lib, c"seccomp_export_bpf")?;
            let filter = Filter {
                ptr: NonNull::new(init(default))
                    .ok_or_else(|| io::Error::other("seccomp_init rejected the default action"))?,
                release,
            };
            let ctx = filter.ptr.as_ptr();
            for arch in &self.architectures {
                let token = match arch.as_str() {
                    "SCMP_ARCH_NATIVE" | "SCMP_ARCH_X86_64" => continue,
                    "SCMP_ARCH_X86" => 0x40000003,
                    "SCMP_ARCH_X32" => 0x4000003e,
                    _ => {
                        return Err(io::Error::other(format!(
                            "unsupported seccomp architecture {arch}"
                        )));
                    }
                };
                let rc = add_arch(ctx, token);
                if rc != -libc::EEXIST {
                    checked(rc, "seccomp_arch_add")?;
                }
            }
            for rule in &self.syscalls {
                let verdict = action(&rule.action, rule.errno_ret)?;
                if rule.names.is_empty() || rule.args.len() > 6 {
                    return Err(io::Error::other("invalid seccomp rule"));
                }
                let comparisons = rule
                    .args
                    .iter()
                    .map(Argument::comparison)
                    .collect::<io::Result<Vec<_>>>()?;
                for name in &rule.names {
                    let name = CString::new(name.as_str())?;
                    let nr = resolve(name.as_ptr());
                    if nr == -1 {
                        return Err(io::Error::other(format!(
                            "libseccomp does not recognize {name:?}"
                        )));
                    }
                    checked(
                        add(
                            ctx,
                            verdict,
                            nr,
                            comparisons.len() as u32,
                            comparisons.as_ptr(),
                        ),
                        &format!("seccomp rule {name:?}"),
                    )?;
                }
            }
            let raw = libc::memfd_create(c"gflux-seccomp".as_ptr(), libc::MFD_CLOEXEC);
            if raw < 0 {
                return Err(io::Error::last_os_error());
            }
            let mut fd = File::from_raw_fd(raw);
            checked(export(ctx, fd.as_raw_fd()), "seccomp_export_bpf")?;
            let n = usize::try_from(fd.metadata()?.len()).map_err(io::Error::other)?;
            if n == 0 || n % 8 != 0 || n / 8 > MAX_SECCOMP_INSNS {
                return Err(io::Error::other("invalid compiled seccomp program size"));
            }
            fd.rewind()?;
            let mut bytes = vec![0; n];
            fd.read_exact(&mut bytes)?;
            Ok(bytes
                .chunks_exact(8)
                .map(|v| u64::from_le_bytes(v.try_into().unwrap()))
                .collect())
        }
    }
}
