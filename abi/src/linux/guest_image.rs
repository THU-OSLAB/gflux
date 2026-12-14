//! Versioned descriptor and start arguments for loading the guest kernel.
use super::host_ops::Operations;
use core::ffi::{c_char, c_int, c_void};

pub const MAGIC: u32 = 0x4746_4e31;
pub const VERSION: u16 = 8;
pub const X86: u16 = 1;
pub const SMP: u32 = 8;
pub const POSIX_USER_RETURN: u32 = 256;
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
pub struct Description {
    pub magic: u32,
    pub version: u16,
    pub arch: u16,
    pub bytes: u32,
    pub features: u32,
    pub max_cpus: u32,
    pub host_bytes: u32,
    pub ops_bytes: u32,
    pub irq_bytes: u32,
    pub physical_base: u64,
    pub signal_slots: u32,
    pub reserved: u32,
}

/// Copied from the guest ELF entry before init memory can be reclaimed.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct Exports {
    pub description: Description,
    pub start: unsafe extern "C" fn(*const Host, *const c_char) -> c_int,
    pub secondary: Option<unsafe extern "C" fn(c_int)>,
    pub syscall: unsafe extern "C" fn(c_int, i64, i64, i64, i64, i64, i64) -> i64,
    pub exec: unsafe extern "C" fn(*const c_char, *mut *mut c_char, *mut *mut c_char) -> i64,
    pub signal: unsafe extern "C" fn(c_int, *mut c_void, *mut c_void) -> c_int,
}

const _: () = assert!(core::mem::size_of::<Exports>() == 88);

#[repr(C)]
#[derive(Default)]
pub struct Host {
    pub interpreter: *const c_char,
    pub hwcap: u64,
    pub hwcap2: u64,
    pub operations: *const Operations,
    pub reserved: usize,
    pub main: Option<unsafe extern "C" fn(*mut c_void)>,
    pub cpus: c_int,
    pub wait_status: *mut c_int,
    pub counter_hz: u64,
}

const _: () = assert!(core::mem::size_of::<Description>() == 48);
const _: () = assert!(core::mem::size_of::<Host>() == 72);
