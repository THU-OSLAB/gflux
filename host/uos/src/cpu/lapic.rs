use core::arch::asm;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use crate::cpu::{irq::IrqSave, msr};

const APIC_ENABLE: u64 = 1 << 11;
const APIC_X2APIC_ENABLE: u64 = 1 << 10;
const APIC_BASE_MASK: u64 = 0xffff_f000;
const CPUID_X2APIC: u32 = 1 << 21;
const X2APIC_MSR_BASE: u32 = 0x800;
const X2APIC_ICR_MSR: u32 = X2APIC_MSR_BASE + (REG_ICR_LOW >> 4) as u32;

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
/* All CPUs share the same xAPIC physical page in host's direct map.
 * RDMSR(IA32_APIC_BASE) otherwise exits KVM on every hot-path IPI.
 */
static LAPIC_BASE: AtomicUsize = AtomicUsize::new(0);
static X2APIC_MODE: AtomicBool = AtomicBool::new(false);

pub struct LocalApic {
    base: usize,
    x2apic: bool,
}

impl LocalApic {
    pub fn enable() -> Self {
        let mut apic_base = unsafe { msr::read(msr::IA32_APIC_BASE) };
        let x2apic = core::arch::x86_64::__cpuid(1).ecx & CPUID_X2APIC != 0;
        apic_base |= APIC_ENABLE;
        if x2apic {
            apic_base |= APIC_X2APIC_ENABLE;
        } else {
            apic_base &= !APIC_X2APIC_ENABLE;
        }
        unsafe { msr::write(msr::IA32_APIC_BASE, apic_base) };

        let base = crate::mm::layout::direct_address(apic_base & APIC_BASE_MASK) as usize;
        LAPIC_BASE.store(base, Ordering::Release);
        X2APIC_MODE.store(x2apic, Ordering::Release);
        let apic = Self { base, x2apic };
        apic.write(
            REG_SPURIOUS,
            apic.read(REG_SPURIOUS) | APIC_SOFTWARE_ENABLE | APIC_SPURIOUS_VECTOR,
        );
        apic
    }

    pub fn current() -> Self {
        let base = LAPIC_BASE.load(Ordering::Acquire);
        Self {
            base: if base != 0 {
                base
            } else {
                crate::mm::layout::direct_address(
                    unsafe { msr::read(msr::IA32_APIC_BASE) } & APIC_BASE_MASK,
                ) as usize
            },
            x2apic: X2APIC_MODE.load(Ordering::Acquire),
        }
    }

    pub fn id(&self) -> u8 {
        let id = self.read(REG_ID);
        u8::try_from(if self.x2apic { id } else { id >> APIC_ID_SHIFT })
            .expect("APIC ID exceeds supported CPU range")
    }

    pub fn is_x2apic(&self) -> bool {
        self.x2apic
    }

    pub fn eoi(&self) {
        self.write(REG_EOI, 0);
    }

    pub fn send_ipi(&self, destination: u8, vector: u8) {
        if self.x2apic {
            Self::write_x2apic_icr(destination, u32::from(vector));
            return;
        }
        /* Runtime fixed IPIs follow xAPIC's ICR2 -> ICR publication order.
         * The MMIO page is UC. Like Linux's xAPIC path, wait for the prior
         * command, but do not issue ID readbacks or wait for completion after
         * publishing this one. INIT/SIPI retain the conservative boot path.
         * Mask local IRQs across the two ICR writes so an interrupt sender
         * cannot replace ICR2 before this ICR low word commits.
         */
        let _irq = IrqSave::new();
        self.wait_icr_idle();
        self.write_raw(REG_ICR_HIGH, u32::from(destination) << APIC_ID_SHIFT);
        self.write_raw(REG_ICR_LOW, u32::from(vector));
    }

    /// Requests for every destination must already be published. This is a
    /// batch of physical fixed/edge unicasts, never APIC broadcast shorthand.
    pub fn send_ipi_mask(&self, mut destinations: u64, vector: u8) {
        if destinations == 0 {
            return;
        }
        if self.x2apic {
            // One publication barrier covers every request in the batch.
            // Keep each ICR write in the hardware IPI-virtualization form.
            Self::publish_x2apic_requests();
            while destinations != 0 {
                let destination = destinations.trailing_zeros() as u8;
                destinations &= destinations - 1;
                Self::write_x2apic_icr_raw(destination, u32::from(vector));
            }
        } else {
            while destinations != 0 {
                let destination = destinations.trailing_zeros() as u8;
                destinations &= destinations - 1;
                self.send_ipi(destination, vector);
            }
        }
    }

    pub fn configure_periodic_timer(&self, vector: u8, initial_count: u32) {
        self.configure_timer(vector, initial_count, LVT_TIMER_PERIODIC);
    }

    pub fn configure_one_shot_timer(&self, vector: u8, initial_count: u32) {
        self.configure_timer(vector, initial_count, 0);
    }

    pub fn timer_count(&self) -> u32 {
        self.read(0x390)
    }

    fn configure_timer(&self, vector: u8, initial_count: u32, mode: u32) {
        self.write(REG_TIMER_DIVIDE, TIMER_DIVIDE_BY_16);
        self.write(REG_LVT_TIMER, u32::from(vector) | mode);
        self.write(REG_TIMER_INITIAL_COUNT, initial_count);
    }

    pub fn send_init(&self, destination: u8) {
        self.write(REG_ESR, 0);
        self.send_icr(destination, ICR_INIT | ICR_LEVEL_ASSERT | ICR_TRIGGER_LEVEL);
        // All supported CPUs are modern x86_64; Linux also uses no legacy
        // 10 ms INIT hold on this class of processor.
        self.send_icr(destination, ICR_INIT | ICR_TRIGGER_LEVEL);
    }

    pub fn send_startup(&self, destination: u8, vector: u8) {
        self.send_icr(destination, ICR_STARTUP | u32::from(vector));
    }

    fn send_icr(&self, destination: u8, command: u32) {
        if self.x2apic {
            Self::write_x2apic_icr(destination, command);
            return;
        }
        self.wait_icr_idle();
        self.write(REG_ICR_HIGH, u32::from(destination) << APIC_ID_SHIFT);
        self.write(REG_ICR_LOW, command);
        self.wait_icr_idle();
    }

    fn write_x2apic_icr(destination: u8, command: u32) {
        Self::publish_x2apic_requests();
        Self::write_x2apic_icr_raw(destination, command);
    }

    fn publish_x2apic_requests() {
        // Intel permits x2APIC WRMSR to overtake earlier stores. Publish
        // pending bits, TLB generations, and AP trampoline state first.
        unsafe { asm!("mfence", "lfence", options(nostack, preserves_flags)) };
    }

    fn write_x2apic_icr_raw(destination: u8, command: u32) {
        unsafe {
            msr::write(
                X2APIC_ICR_MSR,
                (u64::from(destination) << 32) | u64::from(command),
            );
        }
    }

    fn wait_icr_idle(&self) {
        while self.read(REG_ICR_LOW) & ICR_DELIVERY_STATUS != 0 {
            core::hint::spin_loop();
        }
    }

    fn read(&self, offset: usize) -> u32 {
        if self.x2apic {
            unsafe { msr::read(X2APIC_MSR_BASE + (offset >> 4) as u32) as u32 }
        } else {
            unsafe { read_volatile((self.base + offset) as *const u32) }
        }
    }

    fn write(&self, offset: usize, value: u32) {
        if self.x2apic {
            unsafe { msr::write(X2APIC_MSR_BASE + (offset >> 4) as u32, u64::from(value)) };
        } else {
            self.write_raw(offset, value);
            let _ = self.read(REG_ID);
        }
    }

    fn write_raw(&self, offset: usize, value: u32) {
        unsafe { write_volatile((self.base + offset) as *mut u32, value) };
    }
}
