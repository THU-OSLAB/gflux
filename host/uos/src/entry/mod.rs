//! Host syscall, exception and interrupt entry.
pub(crate) mod fault;
pub(crate) mod frame;
pub(crate) mod notify;
pub(crate) mod syscall;

// Boot handoff and sidecar control vectors.
pub const NOTIFY_VECTOR: u8 = 0xf1;
pub const SIDECAR_REQUEST_VECTOR: u8 = 0xf7;
