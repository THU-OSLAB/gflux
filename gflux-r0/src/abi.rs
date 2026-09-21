//! Versioned constants shared by gflux-r0 and the `arch/gflux` ring-3 port.

pub const GFLUX_ABI_MAGIC: u32 = 0x584c_4647; // "GFLX" in little endian.
pub const GFLUX_ABI_VERSION: u16 = 1;

pub const NOTIFY_ENABLED: u64 = 1 << 0;
pub const NOTIFY_IN_HANDLER: u64 = 1 << 1;
pub const NOTIFY_KICK: u64 = 1 << 2;

#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct AbiHeader {
    pub magic: u32,
    pub version: u16,
    pub size: u16,
}

impl AbiHeader {
    pub const fn new<T>() -> Self {
        Self {
            magic: GFLUX_ABI_MAGIC,
            version: GFLUX_ABI_VERSION,
            size: size_of::<T>() as u16,
        }
    }
}
