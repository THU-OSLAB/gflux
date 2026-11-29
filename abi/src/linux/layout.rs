//! Virtual addresses in the host process and its guest image.
pub const PHYS_BASE: u64 = 0x700000000000;
pub const VMALLOC_START: u64 = 0x100000000000;
pub const VMALLOC_END: u64 = 0x200000000000;
