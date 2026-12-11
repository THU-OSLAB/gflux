//! Platform resources used by the manager and virtual machine controller.
#[cfg(target_os = "linux")]
pub mod cgroup;
pub mod console;
pub mod exports;
#[cfg(unix)]
pub mod fd;
pub mod os;
pub mod process;
#[cfg(target_os = "linux")]
pub mod vfio;
#[cfg(target_os = "linux")]
pub mod watch;

#[cfg(unix)]
pub use fd::AsyncFdIo;
pub use os::{Accelerator, Capabilities, Os, Platform, current, display_command};
#[cfg(target_os = "linux")]
pub use watch::Watcher;
