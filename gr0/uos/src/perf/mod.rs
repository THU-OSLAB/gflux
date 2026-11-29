//! Optional performance diagnostics. Ordinary builds contain no benchmark
//! payload, sampling state, dedicated vectors or timestamps in runtime paths.

pub(crate) mod clock;
#[cfg(any(
    test,
    feature = "ipi-bench",
    feature = "ipi-path-probe",
    feature = "exception-probe"
))]
mod stats;

#[cfg(feature = "exception-probe")]
pub(crate) mod exception;
#[cfg(feature = "ipi-bench")]
pub(crate) mod ipi;
#[cfg(feature = "ipi-path-probe")]
pub(crate) mod ipi_path;
