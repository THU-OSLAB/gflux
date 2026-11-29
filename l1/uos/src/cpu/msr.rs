//! Privileged x86 model-specific-register access.
//!
//! Device and CPU-policy modules name the MSR they own and call these raw
//! architectural primitives. Keeping the instructions here avoids embedding a
//! second ad-hoc `rdmsr`/`wrmsr` implementation in LAPIC or per-CPU code.

use core::arch::asm;

pub const IA32_APIC_BASE: u32 = 0x0000_001b;
pub const IA32_GS_BASE: u32 = 0xc000_0101;
pub const IA32_KERNEL_GS_BASE: u32 = 0xc000_0102;
pub const IA32_EFER: u32 = 0xc000_0080;
pub const IA32_STAR: u32 = 0xc000_0081;
pub const IA32_LSTAR: u32 = 0xc000_0082;
pub const IA32_FMASK: u32 = 0xc000_0084;

/// Reads an MSR. The caller must ensure that the MSR exists and is readable at
/// the current privilege level.
#[inline]
pub unsafe fn read(msr: u32) -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "rdmsr",
            in("ecx") msr,
            out("eax") low,
            out("edx") high,
            options(nomem, nostack, preserves_flags)
        );
    }
    (u64::from(high) << u32::BITS) | u64::from(low)
}

/// Writes an MSR. The caller must uphold the register-specific validity and
/// privilege requirements.
#[inline]
pub unsafe fn write(msr: u32, value: u64) {
    unsafe {
        asm!(
            "wrmsr",
            in("ecx") msr,
            in("eax") value as u32,
            in("edx") (value >> u32::BITS) as u32,
            // x2APIC ICR writes publish previously stored cross-CPU state.
            // Keep the compiler memory clobber so it cannot move the WRMSR
            // before a pending bit or TLB request is published.
            options(nostack, preserves_flags)
        );
    }
}
