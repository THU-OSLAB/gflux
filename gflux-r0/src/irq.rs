//! Local interrupt-state primitives for the x86 R0 kernel.

use core::arch::asm;

const RFLAGS_IF: u64 = 1 << 9;

#[must_use = "dropping the guard restores the previous local IRQ state"]
pub struct IrqSave {
    was_enabled: bool,
}

impl IrqSave {
    #[inline]
    pub fn new() -> Self {
        let flags: u64;
        unsafe { asm!("pushfq; pop {}; cli", out(reg) flags) };
        Self {
            was_enabled: flags & RFLAGS_IF != 0,
        }
    }
}

impl Drop for IrqSave {
    #[inline]
    fn drop(&mut self) {
        if self.was_enabled {
            unsafe { asm!("sti") };
        } else {
            unsafe { asm!("cli") };
        }
    }
}

#[inline]
pub fn enable() {
    unsafe { asm!("sti") };
}

#[inline]
pub fn disable() {
    unsafe { asm!("cli") };
}

#[inline]
pub fn enable_and_halt() {
    unsafe { asm!("sti; hlt") };
}
