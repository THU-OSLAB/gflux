//! User-space LibOS runtime and Linux guest-kernel services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

#[path = "../../flux/arch/mod.rs"]
pub mod arch;
pub mod host;
#[path = "../../flux/core/mod.rs"]
mod libos;

pub use host::{arena, cpu, device, memory, protection, runtime, signal, timer, uipi};
pub use libos::{bootstrap, exec, kernel};
