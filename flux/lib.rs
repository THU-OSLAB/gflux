//! User-space LibOS runtime and Linux guest-kernel services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

pub mod arch;
pub mod host;
#[path = "core/mod.rs"]
mod libos;

pub use host::linux::{arena, cpu, device, memory, protection, runtime, signal, timer, uipi};
pub use libos::{bootstrap, exec, kernel};
