//! Raw libseccomp binding used to build one classic BPF program.
use gflux_abi::launch::MAX_SECCOMP_INSNS;
use libloading::Library;
use std::ffi::{CStr, c_char, c_int, c_uint, c_void};
use std::fs::File;
use std::io::{self, Read, Seek};
use std::os::fd::{AsRawFd, FromRawFd};
use std::ptr::NonNull;

/// Layout of libseccomp's scmp_arg_cmp.
#[repr(C)]
pub(super) struct Comparison {
    arg: c_uint,
    op: c_int,
    first: u64,
    second: u64,
}

impl Comparison {
    pub(super) fn new(arg: u32, op: c_int, first: u64, second: u64) -> Self {
        Self {
            arg,
            op,
            first,
            second,
        }
    }
}

type Ctx = *mut c_void;

type AddArch = unsafe extern "C" fn(Ctx, u32) -> c_int;
type Resolve = unsafe extern "C" fn(*const c_char) -> c_int;
type AddRule = unsafe extern "C" fn(Ctx, u32, c_int, c_uint, *const Comparison) -> c_int;
type Export = unsafe extern "C" fn(Ctx, c_int) -> c_int;

pub(super) struct Filter<'a> {
    ptr: NonNull<c_void>,
    release: libloading::Symbol<'a, unsafe extern "C" fn(Ctx)>,
    add_arch: AddArch,
    resolve: Resolve,
    add_rule: AddRule,
    export: Export,
}

impl Drop for Filter<'_> {
    fn drop(&mut self) {
        unsafe { (self.release)(self.ptr.as_ptr()) }
    }
}

pub(super) struct Compiler {
    lib: Library,
}

impl Compiler {
    /// Load libseccomp and verify it targets the x86-64 syscall ABI.
    pub(super) fn load() -> io::Result<Self> {
        // SAFETY: these symbols use libseccomp's stable C ABI. The library
        // outlives every filter context and symbol borrowed from it.
        let lib = unsafe { Library::new("libseccomp.so.2") }.map_err(io::Error::other)?;
        let process_arch: unsafe extern "C" fn() -> u32 =
            unsafe { symbol(&lib, c"seccomp_arch_native")? };
        if unsafe { process_arch() } != 0xc000003e {
            return Err(io::Error::other(
                "seccomp compilation requires the x86-64 syscall ABI",
            ));
        }
        Ok(Self { lib })
    }

    /// Compile a filter whose unmatched syscalls receive `default`.
    ///
    /// Every symbol is resolved before `seccomp_init` allocates a context, so a
    /// missing symbol cannot leak that context.
    pub(super) fn compile_filter(&self, default: u32) -> io::Result<Filter<'_>> {
        unsafe {
            let init: unsafe extern "C" fn(u32) -> Ctx = symbol(&self.lib, c"seccomp_init")?;
            let release = self
                .lib
                .get(b"seccomp_release\0")
                .map_err(io::Error::other)?;
            let add_arch = symbol(&self.lib, c"seccomp_arch_add")?;
            let resolve = symbol(&self.lib, c"seccomp_syscall_resolve_name")?;
            let add_rule = symbol(&self.lib, c"seccomp_rule_add_array")?;
            let export = symbol(&self.lib, c"seccomp_export_bpf")?;
            let ptr = NonNull::new(init(default))
                .ok_or_else(|| io::Error::other("seccomp_init rejected the default action"))?;
            Ok(Filter {
                ptr,
                release,
                add_arch,
                resolve,
                add_rule,
                export,
            })
        }
    }
}

impl Filter<'_> {
    pub(super) fn add_arch(&self, token: u32) -> io::Result<()> {
        let rc = unsafe { (self.add_arch)(self.ptr.as_ptr(), token) };
        if rc != -libc::EEXIST {
            checked(rc, "seccomp_arch_add")?;
        }
        Ok(())
    }

    pub(super) fn resolve(&self, name: &CStr) -> c_int {
        unsafe { (self.resolve)(name.as_ptr()) }
    }

    pub(super) fn add_rule(
        &self,
        action: u32,
        number: c_int,
        comparisons: &[Comparison],
    ) -> io::Result<()> {
        let rc = unsafe {
            (self.add_rule)(
                self.ptr.as_ptr(),
                action,
                number,
                comparisons.len() as u32,
                comparisons.as_ptr(),
            )
        };
        checked(rc, "seccomp_rule_add_array")
    }

    /// Export the verified filter as little-endian sock_filter words.
    pub(super) fn export(&self) -> io::Result<Vec<u64>> {
        let raw = unsafe { libc::memfd_create(c"gflux-seccomp".as_ptr(), libc::MFD_CLOEXEC) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        let mut fd = unsafe { File::from_raw_fd(raw) };
        checked(
            unsafe { (self.export)(self.ptr.as_ptr(), fd.as_raw_fd()) },
            "seccomp_export_bpf",
        )?;
        let length = usize::try_from(fd.metadata()?.len()).map_err(io::Error::other)?;
        if length == 0 || length % 8 != 0 || length / 8 > MAX_SECCOMP_INSNS {
            return Err(io::Error::other("invalid compiled seccomp program size"));
        }
        fd.rewind()?;
        let mut bytes = vec![0; length];
        fd.read_exact(&mut bytes)?;
        Ok(bytes
            .as_chunks::<8>()
            .0
            .iter()
            .map(|word| u64::from_le_bytes(*word))
            .collect())
    }
}

unsafe fn symbol<T: Copy>(lib: &Library, name: &CStr) -> io::Result<T> {
    unsafe { lib.get::<T>(name.to_bytes_with_nul()) }
        .map(|symbol| *symbol)
        .map_err(io::Error::other)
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
