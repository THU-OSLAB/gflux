use core::arch::asm;
use core::sync::atomic::{AtomicU8, Ordering};

use crate::cpu::mpk::{GFLUX_KERNEL_PKRU, valid_gflux_pkru};

const CPUID_EXTENDED_FEATURES: u32 = 7;
const CPUID_PKU: u32 = 1 << 3;
const CR4_PKE: u64 = 1 << 22;
/* CPUID traps under KVM. Discover once, not on every R3/R0 syscall,
 * notification, or exception transition. 0 = unknown, 1 = no, 2 = yes.
 */
static PKU_SUPPORT: AtomicU8 = AtomicU8::new(0);

pub fn supported() -> bool {
    match PKU_SUPPORT.load(Ordering::Acquire) {
        1 => return false,
        2 => return true,
        _ => {}
    }
    let present = core::arch::x86_64::__cpuid(0).eax >= CPUID_EXTENDED_FEATURES
        && core::arch::x86_64::__cpuid_count(CPUID_EXTENDED_FEATURES, 0).ecx & CPUID_PKU != 0;
    PKU_SUPPORT.store(if present { 2 } else { 1 }, Ordering::Release);
    present
}

/// Enable protection-key checks while initially allowing every key. gflux-r3
/// installs its restricted PKRU policy before untrusted application execution.
pub fn enable() -> bool {
    if !supported() {
        return false;
    }

    let mut cr4: u64;
    unsafe {
        asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
        cr4 |= CR4_PKE;
        asm!("mov cr4, {}", in(reg) cr4, options(nomem, nostack, preserves_flags));
        write(GFLUX_KERNEL_PKRU);
    }
    read() == GFLUX_KERNEL_PKRU
}

pub fn read() -> u32 {
    let value: u32;
    unsafe {
        asm!(
            "rdpkru",
            in("ecx") 0_u32,
            out("eax") value,
            out("edx") _,
            options(nomem, nostack, preserves_flags)
        );
    }
    value
}

unsafe fn write(value: u32) {
    unsafe {
        asm!(
            "wrpkru",
            in("eax") value,
            in("ecx") 0_u32,
            in("edx") 0_u32,
            options(nomem, nostack, preserves_flags)
        );
    }
}

pub fn enter_r0_domain() -> Result<u32, ()> {
    if !supported() {
        return Ok(GFLUX_KERNEL_PKRU);
    }
    let interrupted = read();
    // An MPK-off Linux instance does not assign kernel/app authority to PKRU.
    // Keep the domain validity check for bootstrap and MPK-on instances.
    if crate::instance::linux_mpk_filter() && !valid_gflux_pkru(interrupted) {
        return Err(());
    }
    unsafe { write(GFLUX_KERNEL_PKRU) };
    Ok(interrupted)
}

pub fn restore_domain(pkru: u32) -> bool {
    if crate::instance::linux_mpk_filter() && !valid_gflux_pkru(pkru) {
        return false;
    }
    if supported() {
        unsafe { write(pkru) };
        read() == pkru
    } else {
        pkru == GFLUX_KERNEL_PKRU
    }
}
