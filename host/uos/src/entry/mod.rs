//! Authenticated host syscall, exception and return entry paths.
pub(crate) mod exception;
pub(crate) mod fault;
pub(crate) mod registration;
pub(crate) mod return_path;
pub(crate) mod syscall;

pub(crate) mod frame;

pub(crate) mod notify;

// Notification and sidecar control vectors.
pub const NOTIFY_VECTOR: u8 = 0xf1;
pub const NOTIFY_RETURN_VECTOR: u8 = 0xf2;
pub const SIDECAR_REQUEST_VECTOR: u8 = 0xf7;
