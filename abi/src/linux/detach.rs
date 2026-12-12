//! Linux execution mm device and its instance-scoped address space keys.

pub const DEVICE_PATH: &str = "/dev/gflux_detach";
pub const ASPACE_MAP: u64 = 0x4020_4705;
pub const ASPACE_UNMAP: u64 = 0x4020_4706;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Mapping {
    pub key: u32,
    pub prot: u32,
    pub address: u64,
    pub offset: u64,
    pub length: u64,
}

const _: () = assert!(size_of::<Mapping>() == 32);
