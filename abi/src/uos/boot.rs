//! Per-CPU boot records and image sharing metadata.
include!(concat!(env!("OUT_DIR"), "/boot.rs"));

#[repr(C)]
#[derive(Clone, Copy)]
pub struct ReservedRange {
    pub start: u64,
    pub end: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct SharedSegment {
    pub offset: u64,
    pub bytes: u64,
    pub physical: u64,
}

const _: () = assert!(size_of::<SharedSegment>() == 24);

#[repr(C)]
#[derive(Clone, Copy)]
pub struct BootInfo {
    pub magic: u32,
    pub version: u16,
    pub size: u16,
    pub cpu_id: u32,
    pub cpu_count: u32,
    pub memory_start: u64,
    pub memory_size: u64,
    pub tsc_hz: u64,
    pub reserved_count: u64,
    pub reserved: [ReservedRange; BOOT_RESERVED_CAPACITY],
    pub pt_start: u64,
    pub pt_size: u64,
    pub pt_bootstrap_pages: u64,
    /// Unix seconds (UTC) sampled from the guest RTC; MAX means unavailable.
    pub rtc_seconds: u64,
    pub rtc_tsc: u64,
    pub physical_bias: u64,
    pub instance_id: u64,
    pub shared_segments: u64,
    pub shared_count: u64,
    pub seed_state: u64,
}

const _: () = assert!(size_of::<BootInfo>() == 160);
const _: () = assert!(core::mem::offset_of!(BootInfo, rtc_seconds) == 104);
const _: () = assert!(core::mem::offset_of!(BootInfo, reserved) == 48);
const _: () = assert!(core::mem::offset_of!(BootInfo, memory_start) == 16);
const _: () = assert!(core::mem::offset_of!(BootInfo, tsc_hz) == 32);
