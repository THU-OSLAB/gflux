//! Existing Linux-side wire ABI. Requests intentionally retain the historical
//! Flux ioctl type value rather than truncating it to an eight-bit type.
pub const DEVICE_BASE: u64 = 0x1000 << 8;
pub const UINTR_SETUP: u64 = DEVICE_BASE | 1;
pub const START_SHARED: u64 = DEVICE_BASE | 2;
pub const END_SHARED: u64 = DEVICE_BASE | 3;
pub const EXECVE: u64 = DEVICE_BASE | 4;

// Dedicated queued control signal, shared with the LibOS flux_oci UAPI.
// Ordinary host signals retain their interrupted-task semantics.
pub const POSSIBLE_CPUS: u64 = DEVICE_BASE | 0x43;
pub const BIND_WORKER_IRQ: u64 = DEVICE_BASE | 0x40;
pub const WORKER_IRQ_SIGNAL: i32 = 62;
pub const SIGNAL_DOORBELL: i32 = 64;
pub const fn kill_signal(signal: i32) -> u32 {
    1 | ((signal as u32 & 0xff) << 8)
}
