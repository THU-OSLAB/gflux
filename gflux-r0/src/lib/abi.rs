//! Versioned constants shared by gflux-r0 and the `arch/gflux` ring-3 port.

pub const GFLUX_ABI_MAGIC: u32 = 0x584c_4647; // "GFLX" in little endian.
pub const GFLUX_ABI_VERSION: u16 = 1;
pub const GFLUX_BOOT_VERSION: u16 = 5;
pub const GFLUX_BOOT_RESERVED_CAPACITY: usize = 2;
pub const GFLUX_MAX_VCPUS: usize = 16;

pub const NOTIFY_ENABLED: u64 = 1 << 0;
pub const NOTIFY_IN_HANDLER: u64 = 1 << 1;

/// Guest vectors that form the r0/r3 notification and fault fast gates.
pub const NOTIFY_VECTOR: u8 = 0xf1;
pub const NOTIFY_RETURN_VECTOR: u8 = 0xf2;
pub const FAULT_RETURN_VECTOR: u8 = 0xf3;
pub const FAULT_SUCCESS_VECTOR: u8 = 0xf4;
pub const REGISTER_HANDLERS_VECTOR: u8 = 0xf5;
pub const MPK_APP_READY_VECTOR: u8 = 0xf6;
pub const SIDECAR_REQUEST_VECTOR: u8 = 0xf7;
pub const NOTIFY_POLL_VECTOR: u8 = 0xf8;
pub const R0_SYSCALL_TAG: u64 = 1 << 63;
include!(concat!(env!("OUT_DIR"), "/syscalls.rs"));
pub const DEVICE_SOFT_VECTOR: u8 = 8;
pub const DEVICE_IRQ_COUNT: usize = 32;
pub const CONSOLE_SOFT_VECTOR: u8 = 7;
// Per-worker counters; the public C enum is the single source of wire indices.
include!(concat!(env!("OUT_DIR"), "/path_counters.rs"));
pub const GATE_SUCCESS: i64 = 0;
pub const GATE_PERMISSION_DENIED: i64 = -1;
pub const GATE_INVALID_ARGUMENT: i64 = -22;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct LinuxBootInfo {
    pub magic: u32,
    pub version: u16,
    pub size: u16,
    pub cpu_id: u32,
    pub cpu_count: u32,
    pub memory_start: u64,
    pub memory_size: u64,
    pub tsc_hz: u64,
    pub reserved_count: u64,
    pub reserved: [crate::layout::ReservedRange; GFLUX_BOOT_RESERVED_CAPACITY],
    pub pt_start: u64,
    pub pt_size: u64,
    pub pt_bootstrap_pages: u64,
    /// Unix seconds (UTC) sampled from the guest RTC; MAX means unavailable.
    pub rtc_seconds: u64,
    pub rtc_tsc: u64,
}

const _: () = assert!(size_of::<LinuxBootInfo>() == 120);
const _: () = assert!(crate::layout::USER_RESERVED.len() <= GFLUX_BOOT_RESERVED_CAPACITY);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, rtc_seconds) == 104);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, reserved) == 48);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, memory_start) == 16);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, tsc_hz) == 32);

const fn boot_reserved_ranges() -> [crate::layout::ReservedRange; GFLUX_BOOT_RESERVED_CAPACITY] {
    let mut ranges =
        [crate::layout::ReservedRange { start: 0, end: 0 }; GFLUX_BOOT_RESERVED_CAPACITY];
    let mut index = 0;
    while index < crate::layout::USER_RESERVED.len() {
        ranges[index] = crate::layout::USER_RESERVED[index];
        index += 1;
    }
    ranges
}

impl LinuxBootInfo {
    pub const fn new() -> Self {
        Self {
            magic: GFLUX_ABI_MAGIC,
            version: GFLUX_BOOT_VERSION,
            size: size_of::<Self>() as u16,
            cpu_id: 0,
            cpu_count: 1,
            memory_start: crate::layout::LINUX_RAM_START,
            // Filled from the bootloader's actual RAM capacity before entry.
            memory_size: 0,
            tsc_hz: 0,
            reserved_count: crate::layout::USER_RESERVED.len() as u64,
            reserved: boot_reserved_ranges(),
            pt_start: 0,
            pt_size: 0,
            pt_bootstrap_pages: 0,
            rtc_seconds: u64::MAX,
            rtc_tsc: 0,
        }
    }
}

impl Default for LinuxBootInfo {
    fn default() -> Self {
        Self::new()
    }
}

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

/// Software image of the four words created by x86 UINTR hardware. The layout
/// matches Flux's `gflux_uintr_handler`: UIRRV precedes the UIRET frame.
#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct SyntheticUintrFrame {
    pub uirrv: u64,
    pub rip: u64,
    pub rflags: u64,
    pub rsp: u64,
}

/// Linux receives the interrupted domain after r0 has opened kernel key 0.
#[repr(C)]
pub struct LinuxNotificationFrame {
    pub frame: SyntheticUintrFrame,
    pub pkru: u64,
    pub reserved: u64,
}
const _: () = assert!(size_of::<LinuxNotificationFrame>() == 48);
const _: () = assert!(core::mem::offset_of!(LinuxNotificationFrame, pkru) == 32);

pub const UINTR_UIRRV_OFFSET: usize = 0;
pub const UINTR_RIP_OFFSET: usize = size_of::<u64>();
pub const UINTR_RFLAGS_OFFSET: usize = 2 * size_of::<u64>();
pub const UINTR_RSP_OFFSET: usize = 3 * size_of::<u64>();

const _: () = assert!(size_of::<SyntheticUintrFrame>() == 4 * size_of::<u64>());
const _: () = assert!(core::mem::offset_of!(SyntheticUintrFrame, uirrv) == UINTR_UIRRV_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticUintrFrame, rip) == UINTR_RIP_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticUintrFrame, rflags) == UINTR_RFLAGS_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticUintrFrame, rsp) == UINTR_RSP_OFFSET);

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn path_counter_wire_indices_are_stable() {
        use PathCounter::*;
        let expected = [
            Syscalls,
            ContextResume,
            Exceptions,
            Notifications,
            MmFences,
            MmSwitches,
            TlbIpis,
            NotifyIpis,
            NotifyPolls,
            PageFaults,
            TimerSyscalls,
            PcidHits,
            Cr3Flushes,
            TlbAllFlushes,
            NotifySends,
            NotifyReturns,
        ];
        assert_eq!(PathCounter::COUNT, 16);
        assert_eq!(PathCounter::ALL, expected);
        for (index, counter) in expected.into_iter().enumerate() {
            assert_eq!(counter as usize, index);
        }
    }

    #[test]
    fn operation_registry_roundtrips_and_rejects_holes() {
        for &operation in ALL_SYSCALLS {
            assert_eq!(Syscall::try_from(operation as u64), Ok(operation));
        }
        for raw in [
            0,
            5,
            6,
            10,
            12,
            14,
            16,
            17,
            35,
            255,
            257,
            R0_SYSCALL_TAG,
            u64::MAX,
        ] {
            assert_eq!(Syscall::try_from(raw), Err(()));
        }
        assert_eq!(SYSCALL_MAX_OPCODE, Syscall::NotifySend as u64);
    }
}
