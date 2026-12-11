//! Platform-side gflux manager.
pub mod cli;
pub mod launch;

#[cfg(target_os = "linux")]
pub mod oci;
#[cfg(target_os = "linux")]
pub mod runtime;
#[cfg(target_os = "linux")]
mod seccomp;
