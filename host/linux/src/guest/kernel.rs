//! One borrowed guest ABI, retained for the complete host process lifetime.
use super::image::Image;
use gflux_abi::linux::{
    guest_image::{self, Description, Exports, Host},
    host_ops::Operations,
};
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
        let (image, entry) = unsafe { Image::open(path) }?;
        let exports = unsafe { entry() };
        if exports.is_null() {
            return Err(invalid("guest returned no ABI table"));
        }
        // The versioned description is the prefix of every entry table.
        validate(unsafe { &*exports.cast::<Description>() })?;
        let exports = unsafe { exports.read() };
        if exports.secondary.is_some() != (exports.description.features & guest_image::SMP != 0) {
            return Err(invalid("guest SMP entry does not match its features"));
        }
        Ok(Self {
            exports,
            _image: image,
        })
    }

    pub fn description(&self) -> &Description {
        &self.exports.description
    }

    /// # Safety
    /// Caller owns CPU zero and keeps Host pointers live until all guest CPUs retire.
    pub unsafe fn start(&self, host: &Host, command_line: &CStr) -> i32 {
        unsafe { (self.exports.start)(host, command_line.as_ptr()) }
    }

    /// # Safety
    /// Caller owns this CPU's context and frame; CPU zero must enter the same instance.
    pub unsafe fn start_secondary(&self, cpu: usize) {
        let secondary = self
            .exports
            .secondary
            .expect("SMP ABI admitted before CPU creation");
        unsafe { secondary(cpu as c_int) };
    }

    /// # Safety
    /// Active guest context only; pointer arguments obey the Linux syscall's rules.
    pub unsafe fn syscall(&self, number: i64, arguments: [usize; 6]) -> i64 {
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
        unsafe { (self.exports.exec)(path.as_ptr(), argv, env) }
    }

    /// # Safety
    /// Host signal handler only, on the receiving thread, with a writable frame.
    pub unsafe fn signal(&self, signal: i32, info: *mut c_void, frame: *mut c_void) -> i32 {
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
        || description.host_bytes as usize != std::mem::size_of::<Host>()
        || description.ops_bytes as usize != std::mem::size_of::<Operations>()
        || description.irq_bytes as usize != std::mem::size_of::<std::ffi::c_int>()
        || description.max_cpus == 0
        || description.max_cpus > 1024
        || description.physical_base & 4095 != 0
        || description.physical_base == 0
        || description.signal_slots == 0
        || description.signal_slots > 64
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
