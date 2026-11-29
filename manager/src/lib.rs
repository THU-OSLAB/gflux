//! Platform-side gFlux manager.
pub mod cli;
pub use gflux_manager_host::{console, platform, storage};
#[cfg(target_os = "linux")]
pub use gflux_manager_host::{hostfs, stdio_bridge, terminal_bridge, vfio};
pub use gflux_manager_vm::{lifecycle, qemu, qmp};

#[cfg(target_os = "linux")]
pub mod oci;

#[cfg(target_os = "linux")]
pub mod native;

#[cfg(target_os = "linux")]
pub mod runtime;

#[cfg(target_os = "linux")]
mod seccomp;
