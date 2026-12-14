//! Host Linux runtime: the guest kernel process plus its Linux host services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

pub mod confine;
pub mod cpu;
pub mod guest;
pub mod memory;
mod ram;
mod ring;
pub mod runtime;
mod seccomp;
pub mod signal;

pub use guest::{bootstrap, kernel};

/// Terminate the process immediately, without unwinding or atexit handlers.
/// Async-signal-safe.
pub fn exit_now(code: i32) -> ! {
    unsafe { libc::_exit(code) }
}
