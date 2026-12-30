//! Host process launch. Host internals are reached only through their CLI.
pub(crate) mod agent;
mod boot;
pub(crate) mod options;
pub(crate) mod pod;
mod supervise;

pub use supervise::run as supervise;

/// Return free allocator pages once the supervisor has finished OCI setup.
pub(crate) fn release_startup_heap() {
    // Compiling the seccomp filter can leave a large, mostly empty glibc arena.
    #[cfg(target_env = "gnu")]
    unsafe {
        libc::malloc_trim(0);
    }
}
