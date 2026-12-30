//! Host Linux runtime: the guest kernel process plus its Linux host services.
#[cfg(not(target_arch = "x86_64"))]
compile_error!("gflux requires x86_64");

mod confine;
mod cpu;
mod guest;
mod memory;
mod ram;
mod ring;
pub mod runtime;
mod seccomp;
mod signal;

pub use guest::kernel;

/// Terminate the process immediately, without unwinding or atexit handlers.
/// Async-signal-safe.
pub(crate) fn exit_now(code: i32) -> ! {
    // SAFETY: `_exit` terminates the process immediately and is async-signal-safe.
    unsafe { libc::_exit(code) }
}
