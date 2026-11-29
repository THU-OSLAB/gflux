//! Platform-side gFlux manager.
pub mod cli;
pub use gflux_manager_platform as platform;
pub use gflux_manager_platform::{console, storage};
#[cfg(target_os = "linux")]
pub use gflux_manager_platform::{hostfs, stdio_bridge, terminal_bridge, vfio};
pub use gflux_manager_vm::{lifecycle, qemu, qmp};

#[cfg(target_os = "linux")]
pub mod oci;

#[cfg(target_os = "linux")]
pub mod native;

#[cfg(target_os = "linux")]
pub mod runtime;

#[cfg(target_os = "linux")]
mod seccomp;
