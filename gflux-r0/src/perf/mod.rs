//! Feature-gated performance instrumentation and microbenchmarks.
//! Production builds carry no probe state or timing stamps.

#[cfg(feature = "raw-ipi-bench")]
#[path = "../../../tests/r0/raw_ipi.rs"]
pub(crate) mod raw_ipi;

#[cfg(feature = "direct-ipi-bench")]
pub(crate) mod direct_ipi_bench;
#[cfg(feature = "exception-probe")]
pub(crate) mod exception_probe;
#[cfg(feature = "ipi-path-probe")]
pub(crate) mod ipi_path;
