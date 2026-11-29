//! Kernel/user GS ownership for CPL3 entry.

use crate::cpu::msr;

/// Starts with a zero user GS base in `IA32_KERNEL_GS_BASE`.
///
/// The first `swapgs` in `gflux_enter_user` exchanges this value with the
/// per-CPU GS bias. Interrupt entry then swaps the kernel bias back only when
/// the saved CS came from CPL3.
pub fn initialize() {
    unsafe { msr::write(msr::IA32_KERNEL_GS_BASE, 0) };
}
