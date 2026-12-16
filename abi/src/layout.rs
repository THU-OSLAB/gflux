//! Virtual addresses in the host process and its guest image.

/// Guest RAM is mapped here in the host process.
pub const PHYS_BASE: u64 = 0x7000_0000_0000;
/// The guest image is loaded here, above the RAM window.
pub const IMAGE_BASE: u64 = 0x7400_0000_0000;
pub const IMAGE_END: u64 = 0x7800_0000_0000;
