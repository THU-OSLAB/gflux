//! One borrowed guest ABI, retained for the complete host process lifetime.
use super::image::Image;
use gflux_abi::guest_image::{self, Description, Exports, HostInfo};
use gflux_abi::signal::STACK_SLOTS;
use std::ffi::{CStr, c_char, c_int, c_void};
use std::io;
use std::path::Path;

pub struct Kernel {
    exports: Exports,
    _image: Image,
}

impl Kernel {
    /// # Safety
    /// Load only a trusted local guest artifact; its executable segments map into this process.
    pub unsafe fn open(path: &Path) -> io::Result<Self> {
        // SAFETY: caller guarantees `path` is a trusted local guest ELF image.
        let (image, entry) = unsafe { Image::open(path) }?;
        // SAFETY: `entry` is the verified guest ELF entry point returning `&Exports`.
        let exports = unsafe { entry() };
        if exports.is_null() {
            return Err(invalid("guest returned no ABI table"));
        }
        // The versioned description is the prefix of every entry table.
        // SAFETY: `exports` is non-null and starts with `Description` per guest ABI.
        validate(unsafe { &*exports.cast::<Description>() })?;
        // SAFETY: `validate` confirmed the ABI version and size of `Exports`.
        let exports = unsafe { exports.read() };
        Ok(Self {
            exports,
            _image: image,
        })
    }

    pub fn description(&self) -> &Description {
        &self.exports.description
    }

    /// # Safety
    /// Caller owns this CPU. All borrowed data must stay live until every CPU returns.
    pub unsafe fn start(&self, host: &HostInfo, command_line: &CStr, cpu: u32) -> i32 {
        // SAFETY: caller upholds guest start contract and `self._image` keeps code mapped.
        unsafe { (self.exports.start)(host, command_line.as_ptr(), cpu) }
    }

    /// # Safety
    /// Active guest context only; pointer arguments obey the Linux syscall's rules.
    pub unsafe fn syscall(&self, number: i64, arguments: [usize; 6]) -> i64 {
        // SAFETY: caller guarantees active guest context and valid syscall arguments.
        unsafe {
            (self.exports.syscall)(
                number as c_int,
                arguments[0] as i64,
                arguments[1] as i64,
                arguments[2] as i64,
                arguments[3] as i64,
                arguments[4] as i64,
                arguments[5] as i64,
            )
        }
    }

    /// # Safety
    /// Init task only; strings and vectors live. Successful exec may leave via the host frame.
    pub unsafe fn exec(&self, path: &CStr, argv: *mut *mut c_char, env: *mut *mut c_char) -> i64 {
        // SAFETY: caller guarantees init-task context and live NUL-terminated arrays.
        unsafe { (self.exports.exec)(path.as_ptr(), argv, env) }
    }

    /// # Safety
    /// Host signal handler only, on the receiving thread, with a writable frame.
    pub unsafe fn signal(&self, signal: i32, info: *mut c_void, frame: *mut c_void) -> i32 {
        // SAFETY: caller invokes from the host signal handler with live kernel signal args.
        unsafe { (self.exports.signal)(signal, info, frame) }
    }
}

fn validate(description: &Description) -> io::Result<()> {
    let architecture = guest_image::X86;
    if description.magic != guest_image::MAGIC
        || description.version != guest_image::VERSION
        || description.arch != architecture
        || description.reserved != 0
        || description.bytes as usize != std::mem::size_of::<Description>()
        || description.host_bytes as usize != std::mem::size_of::<HostInfo>()
        || description.max_cpus == 0
        || description.max_cpus > 1024
        || description.physical_base != gflux_abi::layout::PHYS_BASE
        || description.signal_slots == 0
        || description.signal_slots > STACK_SLOTS
    {
        return Err(invalid("incompatible guest image ABI"));
    }
    if description.features & guest_image::SMP == 0 && description.max_cpus != 1 {
        return Err(invalid("single-CPU guest advertises multiple CPUs"));
    }
    Ok(())
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}
