use core::arch::asm;

const CPUID_EXTENDED_FEATURES: u32 = 7;
const CPUID_PKU: u32 = 1 << 3;
const CR4_PKE: u64 = 1 << 22;
const PKRU_ALLOW_ALL: u32 = 0;

pub fn supported() -> bool {
    core::arch::x86_64::__cpuid(0).eax >= CPUID_EXTENDED_FEATURES
        && core::arch::x86_64::__cpuid_count(CPUID_EXTENDED_FEATURES, 0).ecx & CPUID_PKU != 0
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
        write(PKRU_ALLOW_ALL);
    }
    read() == PKRU_ALLOW_ALL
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
