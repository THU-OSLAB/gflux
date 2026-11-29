//! Platform-side gflux manager.
pub mod cli;
pub mod launch;
pub use gflux_manager_platform as platform;
#[cfg(target_os = "linux")]
pub use gflux_manager_platform::vfio;
pub use gflux_manager_platform::{console, exports};
pub use gflux_manager_vm::{boot, qemu, qmp};

#[cfg(target_os = "linux")]
pub mod oci;
#[cfg(target_os = "linux")]
pub mod runtime;
#[cfg(target_os = "linux")]
mod seccomp;
