//! Callbacks supplied by the host process to the guest image.
use core::ffi::c_int;

#[repr(C)]
#[derive(Default)]
pub struct Operations {
    /// Borrowed for the guest's lifetime, including execution on the guest root.
    pub diagnostics_fd: c_int,
    /// Borrowed nonblocking signalfd for manager requests.
    pub control_fd: c_int,
    /// Leave the guest on the calling host thread. Does not return.
    pub leave: Option<unsafe extern "C" fn(c_int)>,
}

const _: () = assert!(size_of::<Operations>() == 16);
