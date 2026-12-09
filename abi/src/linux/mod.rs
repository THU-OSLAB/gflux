//! Device and guest-image contracts for host/linux.
pub mod abi;
#[cfg(feature = "alloc")]
pub mod agent;
pub mod elastic;
pub mod guest_image;
pub mod host_ops;
pub mod layout;
pub mod mmap;
pub mod signal;
pub mod switcher;
