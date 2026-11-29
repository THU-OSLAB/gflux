//! Local interrupt-state primitives for the x86 host kernel.

use core::arch::asm;
use core::marker::PhantomData;

const RFLAGS_IF: u64 = 1 << 9;

#[must_use = "dropping the guard restores the previous local IRQ state"]
/// An IRQ-disabled scope. Code inside must not explicitly reenable interrupts.
pub struct IrqSave {
    was_enabled: bool,
    // Restoring another CPU's IF state is never valid.
    _local: PhantomData<*mut ()>,
}

impl IrqSave {
    #[inline]
    pub fn new() -> Self {
        let flags: u64;
        unsafe { asm!("pushfq; pop {}", out(reg) flags, options(preserves_flags)) };
        let was_enabled = flags & RFLAGS_IF != 0;
        if was_enabled {
            unsafe { asm!("cli") };
        }
        Self {
            was_enabled,
            _local: PhantomData,
        }
    }
}

impl Drop for IrqSave {
    #[inline]
    fn drop(&mut self) {
        if self.was_enabled {
            unsafe { asm!("sti") };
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
