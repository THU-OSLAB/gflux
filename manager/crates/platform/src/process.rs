#[cfg(target_os = "linux")]
#[path = "process/linux.rs"]
mod implementation;
#[cfg(windows)]
#[path = "process/windows.rs"]
mod implementation;
pub use implementation::*;

#[cfg(target_os = "linux")]
#[path = "process/identity.rs"]
mod identity;
#[cfg(target_os = "linux")]
pub use identity::ProcessIdentity;
