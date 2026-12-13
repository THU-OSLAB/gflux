//! Device paths, ioctl numbers, and device payloads.
use core::ffi::c_int;

pub const DEVICE_PATH: &str = "/dev/gflux";
pub const MM_DEVICE_PATH: &str = "/dev/gflux_mm";
pub const DEVICE_BASE: u64 = 0x1000 << 8;
pub const POSSIBLE_CPUS: u64 = DEVICE_BASE | 0x43;
pub const REGISTER_RAM: u64 = DEVICE_BASE | 0x46;
pub const PTE_BATCH: u64 = DEVICE_BASE | 0x47;
/// Detach fork supplies the bound parent key. All other creates use zero.
pub const ASPACE_CREATE: u64 = DEVICE_BASE | 0x49;
pub const ASPACE_DESTROY: u64 = DEVICE_BASE | 0x4a;
pub const ASPACE_BIND: u64 = DEVICE_BASE | 0x4b;
pub const MAP_VMALLOC: u64 = DEVICE_BASE | 0x4c;

#[repr(C)]
pub struct SharedCpuCounts {
    pub nr_cpus: c_int,
    pub used_cpus: c_int,
}
