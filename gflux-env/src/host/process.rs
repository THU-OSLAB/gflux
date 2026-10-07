#[cfg(target_os = "linux")]
#[path = "process/linux.rs"]
mod implementation;
#[cfg(windows)]
#[path = "process/windows.rs"]
mod implementation;
pub use implementation::*;
