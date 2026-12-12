//! Host Linux runtime: the guest kernel process plus its Linux host services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

mod arch;
pub mod confine;
pub mod cpu;
pub mod device;
pub mod guest;
pub mod memory;
#[cfg(feature = "ring2")]
mod ram;
pub mod runtime;
mod seccomp;
pub mod signal;

pub use guest::{bootstrap, kernel};
