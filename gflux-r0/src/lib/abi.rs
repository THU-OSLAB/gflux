//! Versioned constants shared by gflux-r0 and the `arch/gflux` ring-3 port.

pub const GFLUX_ABI_MAGIC: u32 = 0x584c_4647; // "GFLX" in little endian.
pub const GFLUX_ABI_VERSION: u16 = 1;
pub const GFLUX_BOOT_VERSION: u16 = 4;
pub const GFLUX_MAX_VCPUS: usize = 16;

pub const NOTIFY_ENABLED: u64 = 1 << 0;
pub const NOTIFY_IN_HANDLER: u64 = 1 << 1;
pub const NOTIFY_KICK: u64 = 1 << 2; // Software analogue of UPID.ON.

/// Guest vectors that form the r0/r3 notification and fault fast gates.
pub const NOTIFY_VECTOR: u8 = 0xf1;
pub const NOTIFY_RETURN_VECTOR: u8 = 0xf2;
pub const FAULT_RETURN_VECTOR: u8 = 0xf3;
pub const FAULT_SUCCESS_VECTOR: u8 = 0xf4;
pub const REGISTER_HANDLERS_VECTOR: u8 = 0xf5;
pub const MPK_APP_READY_VECTOR: u8 = 0xf6;
pub const SIDECAR_REQUEST_VECTOR: u8 = 0xf7;
pub const NOTIFY_POLL_VECTOR: u8 = 0xf8;
pub const NOTIFY_SEND_VECTOR: u8 = 0xf9;
pub const SERVICE_VECTOR: u8 = 0xfa;
pub const SERVICE_PRINT: u64 = 1;
pub const SERVICE_ABORT: u64 = 2;
pub const SERVICE_UNSUPPORTED_HOST: u64 = 3;
pub const SERVICE_TIMER: u64 = 4;
pub const SERVICE_MM_CREATE: u64 = 7;
pub const SERVICE_MM_DESTROY: u64 = 8;
pub const SERVICE_MM_SWITCH: u64 = 9;
pub const SERVICE_MM_INVALIDATE: u64 = 11;
pub const SERVICE_EXCEPTION_REGISTER: u64 = 13;
// Retired opcode: count accidental use, but never resume a Linux context.
pub const SERVICE_CONTEXT_RESUME: u64 = 14;
pub const SERVICE_SET_GSBASE: u64 = 15;
pub const SERVICE_MM_ROOT: u64 = 18;
pub const SERVICE_PATH_COUNTERS: u64 = 19;
pub const SERVICE_CONSOLE_READ: u64 = 20;
pub const SERVICE_CONSOLE_WRITE: u64 = 21;
pub const SERVICE_CONSOLE_NOTIFY: u64 = 22;
pub const SERVICE_PCI_READ: u64 = 23;
pub const SERVICE_PCI_WRITE: u64 = 24;
pub const SERVICE_MMIO_CHECK: u64 = 25;
pub const SERVICE_MSIX_CHECK: u64 = 26;
pub const SERVICE_MSIX_READ: u64 = 27;
pub const SERVICE_MSIX_WRITE: u64 = 28;
pub const SERVICE_IRQ_BIND: u64 = 29;
pub const SERVICE_IRQ_UNBIND: u64 = 30;
pub const SERVICE_IRQ_MESSAGE: u64 = 31;
pub const DEVICE_SOFT_VECTOR: u8 = 8;
pub const DEVICE_IRQ_COUNT: usize = 32;
pub const CONSOLE_SOFT_VECTOR: u8 = 7;
// Per-worker native Linux path counters, sampled only by that worker's Flux.
pub const PATH_SERVICES: usize = 0;
pub const PATH_CONTEXT_RESUME: usize = 1;
pub const PATH_EXCEPTIONS: usize = 2;
pub const PATH_NOTIFICATIONS: usize = 3;
pub const PATH_MM_FENCES: usize = 4;
pub const PATH_MM_SWITCHES: usize = 5;
pub const PATH_TLB_IPIS: usize = 6;
pub const PATH_NOTIFY_IPIS: usize = 7;
pub const PATH_NOTIFY_POLLS: usize = 8;
pub const PATH_PAGE_FAULTS: usize = 9;
pub const PATH_TIMER_SERVICES: usize = 10;
pub const PATH_PCID_HITS: usize = 11;
pub const PATH_CR3_FLUSHES: usize = 12;
pub const PATH_TLB_ALL_FLUSHES: usize = 13;
pub const PATH_NOTIFY_SENDS: usize = 14;
pub const PATH_NOTIFY_RETURNS: usize = 15;
pub const PATH_COUNTER_COUNT_V1: usize = 14;
pub const PATH_COUNTER_COUNT: usize = 16;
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
    pub reserved: [crate::layout::ReservedRange; crate::layout::USER_RESERVED.len()],
    pub pt_start: u64,
    pub pt_size: u64,
    pub pt_bootstrap_pages: u64,
}

const _: () = assert!(size_of::<LinuxBootInfo>() == 104);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, reserved) == 48);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, memory_start) == 16);
const _: () = assert!(core::mem::offset_of!(LinuxBootInfo, tsc_hz) == 32);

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
            reserved: crate::layout::USER_RESERVED,
            pt_start: 0,
            pt_size: 0,
            pt_bootstrap_pages: 0,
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
