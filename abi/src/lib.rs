#![no_std]
//! Runtime-independent boot image and launch contracts.
#[cfg(feature = "alloc")]
extern crate alloc;

#[cfg(feature = "serde")]
pub mod boot;
pub mod elf;
#[cfg(feature = "alloc")]
pub mod launch;
pub mod linux;
pub mod native;
pub mod platform;
