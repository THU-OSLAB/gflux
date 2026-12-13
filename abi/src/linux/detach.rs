//! Linux execution mm device and its instance-scoped address space keys.

pub const DEVICE_PATH: &str = "/dev/gflux_detach";
/// Register the loaded image up to its exclusive end, including BSS.
pub const GUEST: u64 = 0x4707;
pub const RUN: u64 = 0x4708;
pub const LEAVE: u64 = 0x4709;
pub const VUNMAP: u64 = 0x470a;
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
