//! Linux host process launch. Host internals
//! are reached only through their CLI.
pub(crate) mod agent;
mod boot;
mod options;
pub(crate) mod pod;
mod supervise;

pub use supervise::run as supervise;

/// Return free allocator pages once the supervisor has finished OCI setup.
pub(crate) fn release_startup_heap() {
    // Compiling the seccomp filter can leave a large, mostly empty glibc arena.
    #[cfg(target_env = "gnu")]
    // SAFETY: malloc_trim takes no pointers and only releases free heap pages
    // of the current allocator.
    unsafe {
        libc::malloc_trim(0);
    }
}
