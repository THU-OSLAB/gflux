//! Linux host process launch. Host internals
//! are reached only through their CLI.
pub(crate) mod agent;
mod boot;
mod options;
pub(crate) mod pod;
mod supervise;

pub use supervise::run as supervise;
pub use supervise::run_bundle;

/// Return free allocator pages once the supervisor has finished OCI setup.
pub(crate) fn release_startup_heap() {
    // Compiling the seccomp filter can leave a large, mostly empty glibc arena.
    #[cfg(target_env = "gnu")]
    unsafe {
        libc::malloc_trim(0);
    }
}
