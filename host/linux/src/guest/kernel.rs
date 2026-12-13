//! One borrowed guest ABI, retained for the complete host process lifetime.
use super::image::Image;
use gflux_abi::linux::{
    guest_image::{self, Description, Host},
    host_ops::Operations,
};
use std::ffi::{CStr, c_char, c_int, c_void};
use std::io;
use std::path::Path;

type Start = unsafe extern "C" fn(*const Host, *const c_char) -> c_int;
type Secondary = unsafe extern "C" fn(c_int);
type Syscall = unsafe extern "C" fn(c_int, i64, i64, i64, i64, i64, i64) -> i64;
type Exec = unsafe extern "C" fn(*const c_char, *mut *mut c_char, *mut *mut c_char) -> i64;
type Signal = unsafe extern "C" fn(c_int, *mut c_void, *mut c_void) -> c_int;

pub struct Kernel {
    description: Description,
    start: Start,
    secondary: Option<Secondary>,
    syscall: Syscall,
    exec: Exec,
    signal: Signal,
    _image: Image,
}

// SAFETY: CPU ownership and guest locks serialize entry calls while the image lives.
unsafe impl Send for Kernel {}
unsafe impl Sync for Kernel {}

impl Kernel {
    /// # Safety
    /// Load only a trusted local guest artifact; its executable segments map into this process.
    pub unsafe fn open(path: &Path) -> io::Result<Self> {
        // SAFETY: caller guarantees a trusted local guest artifact for Image::open.
        let image = unsafe { Image::open(path) }?;
        // SAFETY: the trusted ABI exports this describe entry returning its static Description.
        let pointer = unsafe {
            let describe: unsafe extern "C" fn() -> *const Description =
                symbol(&image, c"gflux_guest_image_describe")?;
            describe()
        };
        if pointer.is_null() {
            return Err(invalid("guest returned no ABI description"));
        }
        // SAFETY: pointer is non-null and points into the live image.
        let description = unsafe { pointer.read() };
        validate(&description)?;
        let secondary: Option<Secondary> = if description.features & guest_image::SMP != 0 {
            // SAFETY: the SMP guest ABI exports this C entry in the trusted image.
            Some(unsafe { symbol(&image, c"gflux_start_kernel_secondary") }?)
        } else {
            None
        };
        // SAFETY: the guest ABI exports these entries with matching C signatures.
        let (start, syscall, exec, signal): (Start, Syscall, Exec, Signal) = unsafe {
            (
                symbol(&image, c"gflux_guest_image_start")?,
                symbol(&image, c"gflux_syscall_env")?,
                symbol(&image, c"gflux_kernel_exec")?,
                symbol(&image, c"gflux_signal_handler")?,
            )
        };
        Ok(Self {
            description,
            start,
            secondary,
            syscall,
            exec,
            signal,
            _image: image,
        })
    }

    pub fn description(&self) -> &Description {
        &self.description
    }

    /// # Safety
    /// Caller owns CPU zero and keeps Host pointers live until all guest CPUs retire.
    pub unsafe fn start(&self, host: &Host, command_line: &CStr) -> i32 {
        // SAFETY: trusted entry; caller owns CPU zero and keeps Host/command_line live.
        unsafe { (self.start)(host, command_line.as_ptr()) }
    }

    /// # Safety
    /// Caller owns this CPU's context and frame; CPU zero must enter the same instance.
    pub unsafe fn start_secondary(&self, cpu: usize) {
        let secondary = self
            .secondary
            .expect("SMP ABI admitted before CPU creation");
        // SAFETY: secondary is the trusted image entry; caller owns this CPU's context.
        unsafe { secondary(cpu as c_int) };
    }

    /// # Safety
    /// Active guest context only; pointer arguments obey the Linux syscall's rules.
    pub unsafe fn syscall(&self, number: i64, arguments: [usize; 6]) -> i64 {
        // SAFETY: trusted entry; caller guarantees guest context and syscall pointer rules.
        unsafe {
            (self.syscall)(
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
        // SAFETY: trusted entry; caller owns the init task and keeps path, argv, env live.
        unsafe { (self.exec)(path.as_ptr(), argv, env) }
    }

    /// # Safety
    /// Host signal handler only, on the receiving thread, with a writable frame.
    pub unsafe fn signal(&self, signal: i32, info: *mut c_void, frame: *mut c_void) -> i32 {
        // SAFETY: trusted entry; caller provides the writable frame from the signal handler.
        unsafe { (self.signal)(signal, info, frame) }
    }
}

/// # Safety
/// `T` must be the exported pointer-sized C function pointer type for `name`.
unsafe fn symbol<T: Copy>(image: &Image, name: &CStr) -> io::Result<T> {
    let address = image.resolve(name)?;
    assert_eq!(std::mem::size_of::<T>(), std::mem::size_of::<usize>());
    // SAFETY: caller guarantees T is the exported pointer-sized function pointer.
    Ok(unsafe { std::mem::transmute_copy(&address) })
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
