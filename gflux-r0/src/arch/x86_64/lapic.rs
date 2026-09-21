use core::arch::asm;
use core::ptr::{read_volatile, write_volatile};

const IA32_APIC_BASE: u32 = 0x1b;
const APIC_ENABLE: u64 = 1 << 11;
const APIC_X2APIC_ENABLE: u64 = 1 << 10;
const APIC_BASE_MASK: u64 = 0xffff_f000;

const REG_ID: usize = 0x020;
const REG_EOI: usize = 0x0b0;
const REG_SPURIOUS: usize = 0x0f0;
const REG_ESR: usize = 0x280;
const REG_ICR_LOW: usize = 0x300;
const REG_ICR_HIGH: usize = 0x310;
const REG_LVT_TIMER: usize = 0x320;
const REG_TIMER_INITIAL_COUNT: usize = 0x380;
const REG_TIMER_DIVIDE: usize = 0x3e0;

const ICR_DELIVERY_STATUS: u32 = 1 << 12;
const ICR_LEVEL_ASSERT: u32 = 1 << 14;
const ICR_TRIGGER_LEVEL: u32 = 1 << 15;
const ICR_INIT: u32 = 0b101 << 8;
const ICR_STARTUP: u32 = 0b110 << 8;
const APIC_SOFTWARE_ENABLE: u32 = 1 << 8;
const APIC_SPURIOUS_VECTOR: u32 = 0xff;
const APIC_ID_SHIFT: u32 = 24;
const LVT_TIMER_PERIODIC: u32 = 1 << 17;
const TIMER_DIVIDE_BY_16: u32 = 0b0011;

fn rdmsr(msr: u32) -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "rdmsr",
            in("ecx") msr,
            out("eax") low,
            out("edx") high,
            options(nomem, nostack, preserves_flags)
        )
    };
    (u64::from(high) << 32) | u64::from(low)
}

fn wrmsr(msr: u32, value: u64) {
    unsafe {
        asm!(
            "wrmsr",
            in("ecx") msr,
            in("eax") value as u32,
            in("edx") (value >> 32) as u32,
            options(nomem, nostack, preserves_flags)
        )
    };
}

pub struct LocalApic {
    base: usize,
}

impl LocalApic {
    pub fn enable() -> Self {
        let mut apic_base = rdmsr(IA32_APIC_BASE);
        apic_base |= APIC_ENABLE;
        // Keep xAPIC mode even when x2APIC is available. It gives TCG and KVM
        // one bring-up path; x2APIC is a later fast-path optimization.
        apic_base &= !APIC_X2APIC_ENABLE;
        wrmsr(IA32_APIC_BASE, apic_base);

        let apic = Self {
            base: (apic_base & APIC_BASE_MASK) as usize,
        };
        apic.write(
            REG_SPURIOUS,
            apic.read(REG_SPURIOUS) | APIC_SOFTWARE_ENABLE | APIC_SPURIOUS_VECTOR,
        );
        apic
    }

    pub fn current() -> Self {
        Self {
            base: (rdmsr(IA32_APIC_BASE) & APIC_BASE_MASK) as usize,
        }
    }

    pub fn id(&self) -> u8 {
        (self.read(REG_ID) >> APIC_ID_SHIFT) as u8
    }

    pub fn eoi(&self) {
        self.write(REG_EOI, 0);
    }

    pub fn send_ipi(&self, destination: u8, vector: u8) {
        self.send_icr(destination, u32::from(vector));
    }

    pub fn configure_periodic_timer(&self, vector: u8, initial_count: u32) {
        self.configure_timer(vector, initial_count, LVT_TIMER_PERIODIC);
    }

    pub fn configure_one_shot_timer(&self, vector: u8, initial_count: u32) {
        self.configure_timer(vector, initial_count, 0);
    }

    fn configure_timer(&self, vector: u8, initial_count: u32, mode: u32) {
        self.write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
        self.write(REG_LVT_TIMER, u32::from(vector) | mode);
        self.write(REG_TIMER_INITIAL_COUNT, initial_count);
    }

    pub fn start_ap(&self, destination: u8, vector: u8) {
        self.write(REG_ESR, 0);
        self.send_icr(destination, ICR_INIT | ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL);
        delay(200_000);
        self.send_icr(destination, ICR_INIT | ICR_TRIGGER_LEVEL);
        delay(2_000_000);

        self.send_icr(destination, ICR_STARTUP | u32::from(vector));
        delay(200_000);
        self.send_icr(destination, ICR_STARTUP | u32::from(vector));
    }

    fn send_icr(&self, destination: u8, command: u32) {
        self.wait_icr_idle();
        self.write(REG_ICR_HIGH, u32::from(destination) << APIC_ID_SHIFT);
        self.write(REG_ICR_LOW, command);
        self.wait_icr_idle();
    }

    fn wait_icr_idle(&self) {
        while self.read(REG_ICR_LOW) & ICR_DELIVERY_STATUS != 0 {
            core::hint::spin_loop();
        }
    }

    fn read(&self, offset: usize) -> u32 {
        unsafe { read_volatile((self.base + offset) as *const u32) }
    }

    fn write(&self, offset: usize, value: u32) {
        unsafe { write_volatile((self.base + offset) as *mut u32, value) };
        let _ = self.read(REG_ID);
    }
}

fn delay(iterations: usize) {
    for _ in 0..iterations {
        core::hint::spin_loop();
    }
}
