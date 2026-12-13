//! Platform resources used by the manager and virtual machine controller.
pub mod cgroup;
pub mod console;
pub mod exports;
pub mod fd;
pub mod os;
pub mod process;
pub mod vfio;
pub mod watch;

pub use fd::AsyncFdIo;
pub use os::{Accelerator, QEMU_BINARY, display_command, pin_thread};
pub use watch::Watcher;
