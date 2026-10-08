//! Reusable QEMU lifecycle runtime, independent of the guest and CLI.
pub mod cli;
pub mod host;
pub mod qemu;
pub mod qmp;
pub mod runtime;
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
