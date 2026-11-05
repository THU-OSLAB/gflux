//! Linux execution backend: native resources and CPU ownership.
pub mod arch;
pub mod arena;
pub mod bootstrap;
pub mod cpu;
pub mod device;
pub mod exec;
pub mod kernel;
pub mod memory;
pub mod protection;
pub mod runtime;
pub mod signal;
pub mod timer;
pub mod uipi;
