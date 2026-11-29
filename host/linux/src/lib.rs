//! Host Linux runtime: the guest kernel process plus its Linux host services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

mod arch;
pub mod arena;
pub mod cpu;
pub mod device;
pub mod guest;
pub mod memory;
pub mod protection;
pub mod runtime;
pub mod signal;
pub mod timer;
pub mod uipi;

pub use guest::{bootstrap, exec, kernel};
