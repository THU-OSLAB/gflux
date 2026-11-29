//! Device paths, ioctl numbers, and device payloads.
use core::ffi::{c_char, c_int};

pub const DEVICE_PATH: &str = "/dev/gflux";
pub const DEVICE_BASE: u64 = 0x1000 << 8;
pub const START_SHARED: u64 = DEVICE_BASE | 2;
pub const END_SHARED: u64 = DEVICE_BASE | 3;
pub const EXECVE: u64 = DEVICE_BASE | 4;

pub const POSSIBLE_CPUS: u64 = DEVICE_BASE | 0x43;
pub const REGISTER_RAM: u64 = DEVICE_BASE | 0x46;
pub const PTE_PUBLISH: u64 = DEVICE_BASE | 0x47;
pub const PTE_REVOKE: u64 = DEVICE_BASE | 0x48;

#[repr(C)]
pub struct ExecveArgs {
    pub filename: *const c_char,
    pub argv: *const *const c_char,
    pub envp: *const *const c_char,
}
#[repr(C)]
pub struct SharedCpuCounts {
    pub nr_cpus: c_int,
    pub used_cpus: c_int,
}
