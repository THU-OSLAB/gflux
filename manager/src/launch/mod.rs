//! VM launch paths: the uos QEMU supervisor and the native Linux backend.
#[cfg(target_os = "linux")]
pub mod linux;
#[cfg(target_os = "linux")]
pub mod qemu;
#[cfg(not(target_os = "linux"))]
pub mod vm;

#[cfg(target_os = "linux")]
pub use qemu as engine;
#[cfg(not(target_os = "linux"))]
pub use vm as engine;
