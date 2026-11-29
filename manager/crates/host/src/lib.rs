//! Host resources used by the manager and virtual machine controller.
#[cfg(target_os = "linux")]
pub mod cgroup;
pub mod console;
#[cfg(target_os = "linux")]
pub mod file_export;
#[cfg(target_os = "linux")]
pub mod hostfs;
#[cfg(target_os = "linux")]
pub mod oci_console;
pub mod platform;
#[cfg(target_os = "linux")]
pub mod stdio_bridge;
pub mod storage;
#[cfg(target_os = "linux")]
pub mod terminal_bridge;

#[cfg(target_os = "linux")]
pub mod vfio;
