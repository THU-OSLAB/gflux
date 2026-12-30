#![no_std]
//! Runtime-independent boot image, switcher, and launch ABI contracts.

#[cfg(feature = "alloc")]
extern crate alloc;

pub mod abi;
#[cfg(feature = "alloc")]
pub mod agent;
#[cfg(feature = "serde")]
pub mod boot;
pub mod elf;
pub mod guest_image;
#[cfg(feature = "alloc")]
pub mod launch;
pub mod layout;
pub mod signal;
pub mod switcher;
