//! Reusable QEMU lifecycle runtime, independent of the guest and CLI.
pub mod cli;
pub mod lifecycle;
pub mod platform;
pub mod qemu;
pub mod qmp;
pub mod storage;

pub mod console;
#[cfg(target_os = "linux")]
pub mod hostfs;
#[cfg(target_os = "linux")]
pub mod stdio_bridge;
#[cfg(target_os = "linux")]
pub mod terminal_bridge;

#[cfg(target_os = "linux")]
pub mod vfio;

#[cfg(target_os = "linux")]
pub mod oci;

#[cfg(target_os = "linux")]
pub mod native;
