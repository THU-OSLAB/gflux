#![no_std]
//! Runtime-independent boot image and launch contracts.
#[cfg(feature = "alloc")]
extern crate alloc;
pub mod elf;
pub mod limits;

#[cfg(feature = "alloc")]
pub mod launch;

pub mod linux;
pub mod native;

#[cfg(feature = "serde")]
pub mod bootstrap;
