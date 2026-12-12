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

// Entry calls are serialized by CPU ownership and the guest's own locks. The
// image and its immutable function pointers remain alive until all CPUs join.
unsafe impl Send for Kernel {}
unsafe impl Sync for Kernel {}

impl Kernel {
    /// # Safety
    /// Load only a trusted, locally built guest artifact. Its executable
    /// segments become part of this address space.
    pub unsafe fn open(path: &Path) -> io::Result<Self> {
        let image = unsafe { Image::open(path)? };
        let describe: unsafe extern "C" fn() -> *const Description =
            unsafe { symbol(&image, c"gflux_guest_image_describe")? };
        let pointer = unsafe { describe() };
        if pointer.is_null() {
            return Err(invalid("guest returned no ABI description"));
        }
        let description = unsafe { pointer.read() };
        validate(&description)?;
        let secondary: Option<Secondary> = if description.features & guest_image::SMP != 0 {
            Some(unsafe { symbol(&image, c"gflux_start_kernel_secondary")? })
        } else {
            None
        };
        let start: Start = unsafe { symbol(&image, c"gflux_guest_image_start")? };
        let syscall: Syscall = unsafe { symbol(&image, c"gflux_syscall_env")? };
        let exec: Exec = unsafe { symbol(&image, c"gflux_kernel_exec")? };
        let signal: Signal = unsafe { symbol(&image, c"gflux_signal_handler")? };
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
    /// Caller owns CPU zero, registered its host thread context and retains every
    /// pointer in Host until all guest CPUs and deferred entries have retired.
    pub unsafe fn start(&self, host: &Host, command_line: &CStr) -> i32 {
        unsafe { (self.start)(host, command_line.as_ptr()) }
    }

    /// # Safety
    /// The caller owns this logical CPU's registered context and saved exit
    /// frame. CPU zero must be entering the same instance.
    pub unsafe fn start_secondary(&self, cpu: usize) {
        unsafe {
            self.secondary
                .expect("SMP ABI admitted before CPU creation")(cpu as c_int);
        }
    }

    /// # Safety
    /// Call only from an active guest kernel context. Pointer arguments must
    /// obey the specified Linux syscall's access and lifetime rules.
    pub unsafe fn syscall(&self, number: i64, arguments: [usize; 6]) -> i64 {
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
    /// The kernel init task owns this call and all strings and pointer vectors
    /// remain live through exec. Successful exec may leave through the saved
    /// host thread exit frame instead of returning along this stack.
    pub unsafe fn exec(&self, path: &CStr, argv: *mut *mut c_char, env: *mut *mut c_char) -> i64 {
        unsafe { (self.exec)(path.as_ptr(), argv, env) }
    }

    /// # Safety
    /// Called from the host signal handler on the host thread that received
    /// the signal. The signal frame is writable for the whole call.
    pub unsafe fn signal(&self, signal: i32, info: *mut c_void, frame: *mut c_void) -> i32 {
        unsafe { (self.signal)(signal, info, frame) }
    }
}

unsafe fn symbol<T: Copy>(image: &Image, name: &CStr) -> io::Result<T> {
    let address = image.resolve(name)?;
    assert_eq!(std::mem::size_of::<T>(), std::mem::size_of::<usize>());
    // SAFETY: every exported entry is a function pointer of pointer size.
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
