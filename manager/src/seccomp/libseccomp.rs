//! Raw libseccomp binding used to build one classic BPF program.
use gflux_abi::launch::MAX_SECCOMP_INSNS;
use libloading::Library;
use std::ffi::{CStr, c_char, c_int, c_uint, c_void};
use std::fs::File;
use std::io::{self, Read, Seek};
use std::os::fd::AsRawFd;
use std::ptr::NonNull;

use rustix::fs::{MemfdFlags, memfd_create};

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
        // SAFETY: ptr was returned by seccomp_init and is released only here;
        // the release symbol's library outlives the filter.
        unsafe { (self.release)(self.ptr.as_ptr()) }
    }
}

pub(super) struct Compiler {
    lib: Library,
}

impl Compiler {
    /// Load libseccomp and verify it targets the x86-64 syscall ABI.
    pub(super) fn load() -> io::Result<Self> {
        // SAFETY: libseccomp exposes a stable C ABI, and the library outlives
        // every filter context and symbol borrowed from it.
        let lib = unsafe { Library::new("libseccomp.so.2") }.map_err(io::Error::other)?;
        let process_arch: unsafe extern "C" fn() -> u32 = unsafe {
            // SAFETY: libseccomp's stable C ABI defines seccomp_arch_native
            // with this signature.
            symbol(&lib, c"seccomp_arch_native")?
        };
        // SAFETY: process_arch has no arguments and returns the scalar native
        // architecture token.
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
        // SAFETY: each symbol is a stable libseccomp C ABI entry point resolved
        // with its declared signature; `self.lib` outlives every stored symbol.
        let init: unsafe extern "C" fn(u32) -> Ctx = unsafe { symbol(&self.lib, c"seccomp_init")? };
        // SAFETY: seccomp_release has the declared C signature and self.lib
        // outlives the borrowed symbol.
        let release = unsafe {
            self.lib
                .get(b"seccomp_release\0")
                .map_err(io::Error::other)?
        };
        // SAFETY: seccomp_arch_add has the declared C signature.
        let add_arch = unsafe { symbol(&self.lib, c"seccomp_arch_add")? };
        // SAFETY: seccomp_syscall_resolve_name has the declared C signature.
        let resolve = unsafe { symbol(&self.lib, c"seccomp_syscall_resolve_name")? };
        // SAFETY: seccomp_rule_add_array has the declared C signature.
        let add_rule = unsafe { symbol(&self.lib, c"seccomp_rule_add_array")? };
        // SAFETY: seccomp_export_bpf has the declared C signature.
        let export = unsafe { symbol(&self.lib, c"seccomp_export_bpf")? };
        // SAFETY: init was resolved with the seccomp_init signature; it
        // returns a new context or null for this scalar action.
        let ptr = NonNull::new(unsafe { init(default) })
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

impl Filter<'_> {
    pub(super) fn add_arch(&self, token: u32) -> io::Result<()> {
        // SAFETY: ptr is a live context owned by self and token is scalar.
        let rc = unsafe { (self.add_arch)(self.ptr.as_ptr(), token) };
        if rc != -libc::EEXIST {
            checked(rc, "seccomp_arch_add")?;
        }
        Ok(())
    }

    pub(super) fn resolve(&self, name: &CStr) -> c_int {
        // SAFETY: name is valid for the call and the symbol has the declared
        // C signature.
        unsafe { (self.resolve)(name.as_ptr()) }
    }

    pub(super) fn add_rule(
        &self,
        action: u32,
        number: c_int,
        comparisons: &[Comparison],
    ) -> io::Result<()> {
        // SAFETY: ptr is a live context owned by self; comparisons points to
        // `comparisons.len()` initialized C-layout entries for the call.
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
        let mut fd = File::from(memfd_create(c"gflux-seccomp", MemfdFlags::CLOEXEC)?);
        // SAFETY: ptr is a live context owned by self and the open memfd
        // descriptor stays open while libseccomp writes the program.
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
    // SAFETY: the caller guarantees T matches the C signature of the named
    // symbol and that lib outlives the returned copy.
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
