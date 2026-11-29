//! L1 Linux runtime: the LibOS user process plus its Linux kernel services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

mod arch;
pub mod host;
mod libos;

pub use host::{arena, cpu, device, memory, protection, runtime, signal, timer, uipi};
pub use libos::{bootstrap, exec, kernel};
