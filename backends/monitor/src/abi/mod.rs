//! Versioned constants shared by backends/monitor and the `arch/gflux` ring-3 port.

pub const GFLUX_BOOT_MAGIC: u32 = 0x584c_4647; // "GFLX" in little endian.
pub const GFLUX_BOOT_VERSION: u16 = 9;
pub const GFLUX_BOOT_RESERVED_CAPACITY: usize = 2;
pub const GFLUX_MAX_R0CPUS: usize = 16;
include!(concat!(env!("OUT_DIR"), "/platform_constants.rs"));

pub const NOTIFY_ENABLED: u64 = 1 << 0;
pub const NOTIFY_IN_HANDLER: u64 = 1 << 1;

/// Hardware notification plus R0 bootstrap diagnostic vectors. Native R3 calls use SYSCALL.
pub const NOTIFY_VECTOR: u8 = 0xf1;
pub const NOTIFY_RETURN_VECTOR: u8 = 0xf2;
pub const FAULT_RETURN_VECTOR: u8 = 0xf3;
pub const FAULT_SUCCESS_VECTOR: u8 = 0xf4;
pub const MPK_APP_READY_VECTOR: u8 = 0xf6;
pub const SIDECAR_REQUEST_VECTOR: u8 = 0xf7;
pub const R0_SYSCALL_TAG: u64 = 1 << 63;
include!(concat!(env!("OUT_DIR"), "/syscalls.rs"));
include!(concat!(env!("OUT_DIR"), "/notify_constants.rs"));
const _: () = assert!(NOTIFY_DEVICE_BASE as usize + NOTIFY_DEVICE_COUNT <= NOTIFY_BITS);
const _: () = assert!(NOTIFY_BITS == u64::BITS as usize);
const _: () = assert!(NOTIFY_TIMER < NOTIFY_IPI_BASE);
const _: () = assert!(NOTIFY_IPI_BASE < NOTIFY_CONSOLE && NOTIFY_CONSOLE < NOTIFY_DEVICE_BASE);
// Per-CPU counters; the public C enum is the single source of wire indices.
include!(concat!(env!("OUT_DIR"), "/path_counters.rs"));
pub const CONSOLE_WRITE_RAW: u64 = 0;
pub const CONSOLE_WRITE_TEXT: u64 = 1;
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
    pub reserved: [crate::mm::layout::ReservedRange; GFLUX_BOOT_RESERVED_CAPACITY],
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

const _: () = assert!(size_of::<LinuxBootInfo>() == 160);
const _: () = assert!(crate::mm::layout::USER_RESERVED.len() <= GFLUX_BOOT_RESERVED_CAPACITY);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, rtc_seconds) == 104);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, reserved) == 48);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, memory_start) == 16);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, tsc_hz) == 32);

const fn boot_reserved_ranges() -> [crate::mm::layout::ReservedRange; GFLUX_BOOT_RESERVED_CAPACITY]
{
    let mut ranges =
        [crate::mm::layout::ReservedRange { start: 0, end: 0 }; GFLUX_BOOT_RESERVED_CAPACITY];
    let mut index = 0;
    while index < crate::mm::layout::USER_RESERVED.len() {
        ranges[index] = crate::mm::layout::USER_RESERVED[index];
        index += 1;
    }
    ranges
}

impl LinuxBootInfo {
    pub const fn new() -> Self {
        Self {
            magic: GFLUX_BOOT_MAGIC,
            version: GFLUX_BOOT_VERSION,
            size: size_of::<Self>() as u16,
            cpu_id: 0,
            cpu_count: 1,
            memory_start: crate::mm::layout::LINUX_RAM_START,
            // Filled from the bootloader's actual RAM capacity before entry.
            memory_size: 0,
            tsc_hz: 0,
            reserved_count: crate::mm::layout::USER_RESERVED.len() as u64,
            reserved: boot_reserved_ranges(),
            pt_start: 0,
            pt_size: 0,
            pt_bootstrap_pages: 0,
            rtc_seconds: u64::MAX,
            rtc_tsc: 0,
            physical_bias: 0,
            instance_id: 1,
            shared_segments: 0,
            shared_count: 0,
            seed_state: 0,
        }
    }
}

impl Default for LinuxBootInfo {
    fn default() -> Self {
        Self::new()
    }
}

/// Software image of the four words created by x86 UINTR hardware. The layout
/// retains the UINTR field order; native R3 restores it through its software return.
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
        assert_eq!(ALL_SYSCALLS.len(), 27);
        for raw in 1..=26 {
            assert!(Syscall::try_from(raw).is_ok());
        }
        for raw in (27..=255).chain([0, 257, R0_SYSCALL_TAG, u64::MAX]) {
            assert_eq!(Syscall::try_from(raw), Err(()));
        }
        assert_eq!(SYSCALL_MAX_OPCODE, Syscall::NotifySend as u64);
    }
}

pub mod context;
pub mod instance;
pub mod return_path;

pub(crate) use gflux_abi::limits;
