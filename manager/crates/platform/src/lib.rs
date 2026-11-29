//! Platform resources used by the manager and virtual machine controller.
#[cfg(target_os = "linux")]
pub mod cgroup;
pub mod console;
pub mod exports;
pub mod os;
pub mod process;
#[cfg(target_os = "linux")]
pub mod vfio;

pub use os::{Accelerator, Capabilities, Os, Platform, current, display_command};
