//! Callbacks supplied by the host process to the guest image.
use core::ffi::{c_char, c_int, c_void};

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct TimerArgs {
    pub cpu: c_int,
    pub oneshot: c_int,
}

#[repr(C)]
#[derive(Default)]
pub struct Operations {
    pub print: Option<unsafe extern "C" fn(*const c_char, c_int)>,
    pub panic: Option<unsafe extern "C" fn()>,
    pub leave: Option<unsafe extern "C" fn(c_int)>,
    pub allocate: Option<unsafe extern "C" fn(u64) -> *mut c_void>,
    pub free: Option<unsafe extern "C" fn(*mut c_void)>,
    pub pages: Option<unsafe extern "C" fn(*mut c_void, u64, u64, c_int) -> *mut c_void>,
    pub timer: Option<unsafe extern "C" fn(*mut TimerArgs) -> *mut c_void>,
    pub arm_timer: Option<unsafe extern "C" fn(*mut c_void, u64) -> c_int>,
}

const _: () = assert!(size_of::<Operations>() == 64);
