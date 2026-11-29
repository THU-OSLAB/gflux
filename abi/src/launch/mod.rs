//! Bounded workload launch format shared by the manager and guest init.
//! The manager validates external OCI input; init only decodes this format.
mod codec;
mod types;

pub use types::*;
