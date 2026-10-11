#![no_std]
//! Code shared by the R0 kernel and host tools, with no runtime dependencies.
#[path = "lib/elf.rs"]
pub mod elf;
#[path = "lib/limits.rs"]
pub mod limits;
