//! Existing Linux-side wire ABI. Requests intentionally retain the historical
//! Flux ioctl type value rather than truncating it to an eight-bit type.
pub const DEVICE_BASE: u64 = 0x1000 << 8;
pub const UINTR_SETUP: u64 = DEVICE_BASE | 1;
pub const START_SHARED: u64 = DEVICE_BASE | 2;
pub const END_SHARED: u64 = DEVICE_BASE | 3;
pub const EXECVE: u64 = DEVICE_BASE | 4;

pub const fn request(direction: u64, kind: u8, number: u8, bytes: usize) -> u64 {
    (direction << 30) | ((bytes as u64) << 16) | ((kind as u64) << 8) | number as u64
}

#[repr(C)]
#[derive(Default)]
pub struct InterruptCaps {
    pub abi_version: u32,
    pub max_vectors: u32,
    pub max_targets: u32,
    pub state_mode: u32,
    pub features: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct InterruptHandler {
    pub address: u64,
    pub flags: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct SignalContext {
    pub scratch: u64,
    pub reserved: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct Doorbell {
    pub tid: u32,
    pub flags: u32,
    pub hart: u64,
    pub map_bytes: u64,
    pub reserved: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct ProtectionSetup {
    pub entry: u64,
    pub scratch: u64,
    pub signal_entry: u64,
    pub application_rights: u64,
}

pub const INTERRUPT_ABI: u32 = 2;
pub const INTERRUPT_CSR_STATE: u32 = 2;
pub const CAP_DOORBELL: u64 = 1 << 3;
pub const CAP_SIGNAL_CONTEXT: u64 = 1 << 4;
pub const GET_CAPS: u64 = request(2, b'U', 0x40, 24);
pub const REGISTER_HANDLER: u64 = request(1, b'U', 0x41, 16);
pub const UNREGISTER_HANDLER: u64 = request(0, b'U', 0x42, 0);
pub const REGISTER_SIGNAL_CONTEXT: u64 = request(1, b'U', 0x49, 16);
pub const REGISTER_DOORBELL: u64 = request(2, b'U', 0x4a, 32);
pub const ENABLE_PROTECTION: u64 = request(1, b'P', 0x40, 32);
pub const DISABLE_PROTECTION: u64 = request(0, b'P', 0x42, 0);
// __NR_arch_specific_syscall + 15 in the Linux RV64 UAPI.
pub const RISCV_FLUSH_ICACHE: i64 = 259;

// Dedicated queued control signal, shared with the LibOS flux_oci UAPI.
// Ordinary host signals retain their interrupted-task semantics.
pub const SIGNAL_DOORBELL: i32 = 64;
pub const fn kill_signal(signal: i32) -> u32 {
    1 | ((signal as u32 & 0xff) << 8)
}
