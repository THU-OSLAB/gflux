//! CPU features, XSTATE, and TSC facilities for each CPU.
pub(crate) mod deadline;
pub(crate) mod gdt;
pub(crate) mod idt;
pub(crate) mod irq;
pub(crate) mod lapic;
pub(crate) mod mpk;
pub(crate) mod msr;
pub(crate) mod notify;
pub(crate) mod percpu;
pub(crate) mod pkru;
pub(crate) mod smp;
pub(crate) mod timer;
pub(crate) mod tsc;
pub(crate) mod user_gs;
use core::arch::asm;
use core::sync::atomic::{AtomicU64, Ordering};

const CPUID_FEATURES: u32 = 1;
const CPUID_EXTENDED_FEATURES: u32 = 7;
const CPUID_XSTATE: u32 = 0x0d;
const CPUID_TSC_RATIO: u32 = 0x15;
const FEATURE_FSGSBASE: u32 = 1;
const FEATURE_XSAVE: u32 = 1 << 26;
const CR0_MP: u64 = 1 << 1;
const CR0_EM: u64 = 1 << 2;
const CR0_TS: u64 = 1 << 3;
const CR0_WRITE_PROTECT: u64 = 1 << 16;
const CR4_OSFXSR: u64 = 1 << 9;
const CR4_OSXMMEXCPT: u64 = 1 << 10;
const CR4_FSGSBASE: u64 = 1 << 16;
const CR4_OSXSAVE: u64 = 1 << 18;
const XSTATE_X87: u32 = 1;
const XSTATE_SSE: u32 = 1 << 1;
const XSTATE_YMM: u32 = 1 << 2;
const XSTATE_AVX512: u32 = (1 << 5) | (1 << 6) | (1 << 7);
const XSTATE_PKRU: u32 = 1 << 9;
const XSAVE_LEGACY_BYTES: usize = 512;
const XSAVE_HEADER_BYTES: usize = 64;
static TSC_HZ: AtomicU64 = AtomicU64::new(0);
crate::cpu::percpu::def_percpu! {
    shared static XSTATE_MASK: AtomicU64 = AtomicU64::new(0);
}

pub(crate) fn xstate_mask() -> u64 {
    XSTATE_MASK.current().load(Ordering::Relaxed)
}

crate::cpu::percpu::def_percpu! {
    static LOCAL_PF_RF_SAFE: bool = false;
}

/// Current host has no runtime DR-register writer or hardware-breakpoint API.
/// Capture that invariant once, not with a potentially intercepted MOV DR
/// on every PF. guest can also query it once for subsequent signal returns.
/// A future debug-register owner must revoke both this permission and guest's
/// cached return permission before enabling a breakpoint. External changes to
/// guest debug registers after initialization are not supported. TF/XOL/ptrace
/// remain slow cases.
pub fn local_pf_rf_safe() -> bool {
    LOCAL_PF_RF_SAFE.access().with(|safe| *safe)
}

#[repr(C, align(64))]
struct EmptyXstate([u8; XSAVE_LEGACY_BYTES + XSAVE_HEADER_BYTES]);
static EMPTY_XSTATE: EmptyXstate = EmptyXstate([0; XSAVE_LEGACY_BYTES + XSAVE_HEADER_BYTES]);

pub fn enable() {
    let dr7: u64;
    unsafe { asm!("mov {}, dr7", out(reg) dr7, options(nomem, nostack, preserves_flags)) };
    LOCAL_PF_RF_SAFE
        .access()
        .with_mut(|safe| *safe = dr7 & 0xff == 0);
    let basic = core::arch::x86_64::__cpuid(CPUID_FEATURES);
    let extended = core::arch::x86_64::__cpuid_count(CPUID_EXTENDED_FEATURES, 0);
    assert!(
        extended.ebx & FEATURE_FSGSBASE != 0,
        "Linux guest entry needs FSGSBASE"
    );
    assert!(
        basic.ecx & FEATURE_XSAVE != 0,
        "Linux guest entry needs XSAVE"
    );
    let mut cr0: u64;
    let mut cr4: u64;
    unsafe {
        asm!("mov {}, cr0", out(reg) cr0, options(nomem, nostack, preserves_flags));
        cr0 = (cr0 | CR0_MP | CR0_WRITE_PROTECT) & !(CR0_EM | CR0_TS);
        asm!("mov cr0, {}", in(reg) cr0, options(nostack, preserves_flags));
        asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags));
        cr4 |= CR4_OSFXSR | CR4_OSXMMEXCPT | CR4_FSGSBASE | CR4_OSXSAVE;
        asm!("mov cr4, {}", in(reg) cr4, options(nostack, preserves_flags));
    }
    let supported = core::arch::x86_64::__cpuid_count(CPUID_XSTATE, 0).eax;
    let mut xcr0 = supported & (XSTATE_X87 | XSTATE_SSE | XSTATE_YMM);
    if supported & XSTATE_AVX512 == XSTATE_AVX512 && xcr0 & XSTATE_YMM != 0 {
        xcr0 |= XSTATE_AVX512;
    }
    unsafe {
        asm!("xsetbv", in("ecx") 0_u32, in("eax") xcr0, in("edx") 0_u32, options(nostack));
        asm!("fninit", options(nostack));
    }
    // PKRU is saved explicitly by the r0 entry/return protocol. Never enable
    // its XSAVE component: CPL3 XRSTOR must not become a second WRPKRU gate.
    let observed: u32;
    unsafe {
        asm!("xgetbv", in("ecx") 0_u32, out("eax") observed, out("edx") _,
             options(nomem, nostack, preserves_flags));
    }
    assert_eq!(observed, xcr0);
    assert_eq!(observed & XSTATE_PKRU, 0);
    assert!(
        core::arch::x86_64::__cpuid_count(CPUID_XSTATE, 0).ebx <= 4096,
        "resident XSTATE exceeds its host reserve"
    );
    XSTATE_MASK
        .current()
        .store(u64::from(observed), Ordering::Release);
    if crate::cpu::pkru::supported() {
        assert!(crate::cpu::pkru::restore_domain(
            crate::cpu::mpk::GFLUX_APP_PKRU
        ));
        // RFBM = EDX:EAX & XCR0. Requesting only the disabled PKRU component
        // must leave PKRU unchanged, even with an all-initial-state header.
        // This probe runs on r0's supervisor stack, not a pkey-0 CPL3 stack.
        unsafe {
            asm!("xrstor [{}]", in(reg) core::ptr::addr_of!(EMPTY_XSTATE),
                 in("eax") XSTATE_PKRU, in("edx") 0_u32, options(nostack));
        }
        let pkru = crate::cpu::pkru::read();
        assert!(crate::cpu::pkru::restore_domain(
            crate::cpu::mpk::GFLUX_KERNEL_PKRU
        ));
        assert_eq!(pkru, crate::cpu::mpk::GFLUX_APP_PKRU);
        crate::println!(
            "[gflux-uos] Linux xstate isolation passed: pkru_disabled=1 xrstor_preserves_pkru=1"
        );
    }
}

pub fn tsc_hz() -> u64 {
    let cached = TSC_HZ.load(Ordering::Acquire);
    if cached != 0 {
        return cached;
    }
    if core::arch::x86_64::__cpuid(0).eax >= CPUID_TSC_RATIO {
        let leaf = core::arch::x86_64::__cpuid(CPUID_TSC_RATIO);
        if leaf.eax != 0 && leaf.ebx != 0 && leaf.ecx != 0 {
            let hz = u64::from(leaf.ecx) * u64::from(leaf.ebx) / u64::from(leaf.eax);
            TSC_HZ.store(hz, Ordering::Release);
            return hz;
        }
    }
    let hz = calibrate_pit();
    TSC_HZ.store(hz, Ordering::Release);
    hz
}

// Q35 legacy-PIT fallback, following Linux arch/x86/kernel/tsc.c's mode-0
// channel-2 calibration. This runs once in r0, never on an IRQ fast path.
fn calibrate_pit() -> u64 {
    const PIT_HZ: u64 = 1_193_182;
    const LATCH: u16 = (PIT_HZ / 100) as u16;
    const CONTROL: u16 = 0x43;
    const CHANNEL_2: u16 = 0x42;
    const SPEAKER: u16 = 0x61;
    const MODE_0_CHANNEL_2: u8 = 0xb0;
    const OUT_2: u8 = 1 << 5;
    const SPEAKER_ENABLE: u8 = 1 << 1;
    const GATE_2: u8 = 1;
    const MAX_POLLS: usize = 1_000_000;
    unsafe {
        let saved = inb(SPEAKER);
        outb(SPEAKER, (saved & !SPEAKER_ENABLE) | GATE_2);
        outb(CONTROL, MODE_0_CHANNEL_2);
        outb(CHANNEL_2, LATCH as u8);
        outb(CHANNEL_2, (LATCH >> 8) as u8);
        let start = tsc();
        let mut polls = 0;
        while inb(SPEAKER) & OUT_2 == 0 && polls < MAX_POLLS {
            polls += 1;
        }
        let elapsed = tsc() - start;
        outb(SPEAKER, saved);
        if polls < 2 || polls == MAX_POLLS {
            return 0;
        }
        elapsed.saturating_mul(PIT_HZ) / u64::from(LATCH)
    }
}

pub fn tsc() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!("lfence; rdtsc", out("eax") low, out("edx") high, options(nostack));
    }
    (u64::from(high) << 32) | u64::from(low)
}

unsafe fn inb(port: u16) -> u8 {
    let value: u8;
    unsafe {
        asm!("in al, dx", in("dx") port, out("al") value, options(nostack, nomem));
    }
    value
}

unsafe fn outb(port: u16, value: u8) {
    unsafe {
        asm!("out dx, al", in("dx") port, in("al") value, options(nostack, nomem));
    }
}

const CPUID_APIC: u32 = 1 << 9;
const CPUID_VMX: u32 = 1 << 5;
const CPUID_X2APIC: u32 = 1 << 21;
const CPUID_PKU: u32 = 1 << 3;
#[derive(Clone, Copy)]
pub struct CpuFeatures {
    pub apic: bool,
    pub x2apic: bool,
    pub vmx: bool,
    pub pku: bool,
}

pub fn cpu_features() -> CpuFeatures {
    let leaf1 = core::arch::x86_64::__cpuid(1);
    let leaf7 = core::arch::x86_64::__cpuid_count(7, 0);
    CpuFeatures {
        apic: leaf1.edx & CPUID_APIC != 0,
        x2apic: leaf1.ecx & CPUID_X2APIC != 0,
        vmx: leaf1.ecx & CPUID_VMX != 0,
        pku: leaf7.ecx & CPUID_PKU != 0,
    }
}
