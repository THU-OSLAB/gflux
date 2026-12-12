//! Callbacks supplied by the host process to the guest image.
use core::ffi::{c_int, c_void};

#[repr(C)]
#[derive(Default)]
pub struct Operations {
    /// Borrowed for the guest's lifetime, including execution on the guest root.
    pub diagnostics_fd: c_int,
    /// Borrowed nonblocking signalfd for manager requests.
    pub control_fd: c_int,
    pub leave: Option<unsafe extern "C" fn(c_int)>,
    pub allocate: Option<unsafe extern "C" fn(u64) -> *mut c_void>,
    pub free: Option<unsafe extern "C" fn(*mut c_void)>,
    pub pages: Option<unsafe extern "C" fn(*mut c_void, u64, u64, c_int) -> *mut c_void>,
}

const _: () = assert!(size_of::<Operations>() == 40);
