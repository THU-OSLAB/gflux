use core::arch::{asm, global_asm};

global_asm!(include_str!("boot.S"), options(att_syntax));
global_asm!(include_str!("ap_trampoline.S"), options(att_syntax));
global_asm!(include_str!("trap.S"), options(att_syntax));
global_asm!(include_str!("user.S"), options(att_syntax));

mod gdt;
mod lapic;
mod smp;

const IDT_ENTRIES: usize = 256;
const PAGE_FAULT_VECTOR: usize = 14;
const FAST_RETURN_VECTOR: u8 = 0xf2;
const SPURIOUS_VECTOR: usize = 0xff;

#[repr(C, packed)]
#[derive(Clone, Copy)]
struct IdtEntry {
    offset_low: u16,
    selector: u16,
    ist: u8,
    attributes: u8,
    offset_mid: u16,
    offset_high: u32,
    reserved: u32,
}

impl IdtEntry {
    const MISSING: Self = Self {
        offset_low: 0,
        selector: 0,
        ist: 0,
        attributes: 0,
        offset_mid: 0,
        offset_high: 0,
        reserved: 0,
    };

    fn interrupt(handler: usize) -> Self {
        Self::new(handler, 0x8e)
    }

    fn user_interrupt(handler: usize) -> Self {
        Self::new(handler, 0xee)
    }

    fn new(handler: usize, attributes: u8) -> Self {
        Self {
            offset_low: handler as u16,
            selector: 0x08,
            ist: 0,
            attributes,
            offset_mid: (handler >> 16) as u16,
            offset_high: (handler >> 32) as u32,
            reserved: 0,
        }
    }
}

#[repr(C, packed)]
struct DescriptorTablePointer {
    limit: u16,
    base: u64,
}

static mut IDT: [IdtEntry; IDT_ENTRIES] = [IdtEntry::MISSING; IDT_ENTRIES];

unsafe extern "C" {
    fn gflux_page_fault_entry();
    fn gflux_notify_vector_entry();
    fn gflux_fast_return_entry();
    fn gflux_spurious_vector_entry();
}

pub fn init_idt() {
    unsafe {
        IDT[PAGE_FAULT_VECTOR] = IdtEntry::interrupt(gflux_page_fault_entry as *const () as usize);
        IDT[usize::from(smp::NOTIFY_VECTOR)] =
            IdtEntry::interrupt(gflux_notify_vector_entry as *const () as usize);
        IDT[usize::from(FAST_RETURN_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fast_return_entry as *const () as usize);
        IDT[SPURIOUS_VECTOR] =
            IdtEntry::interrupt(gflux_spurious_vector_entry as *const () as usize);
    }
    load_idt();
}

pub fn load_idt() {
    let pointer = DescriptorTablePointer {
        limit: (size_of::<[IdtEntry; IDT_ENTRIES]>() - 1) as u16,
        base: core::ptr::addr_of!(IDT) as u64,
    };
    unsafe {
        asm!("lidt [{}]", in(reg) &pointer, options(readonly, nostack, preserves_flags));
    }
}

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
        apic: leaf1.edx & (1 << 9) != 0,
        x2apic: leaf1.ecx & (1 << 21) != 0,
        vmx: leaf1.ecx & (1 << 5) != 0,
        pku: leaf7.ecx & (1 << 3) != 0,
    }
}

pub fn bring_up_aps() -> (u8, u8) {
    smp::bring_up_aps()
}

pub fn ipi_self_test(online: u8, bsp_id: u8) {
    smp::ipi_self_test(online, bsp_id);
}

pub fn benchmark_ipi(online: u8, bsp_id: u8) {
    smp::benchmark_ipi(online, bsp_id);
}

#[unsafe(no_mangle)]
extern "C" fn gflux_interrupt(vector: u64, _frame: *const u64) {
    match vector as u8 {
        smp::NOTIFY_VECTOR => {
            smp::handle_notify_interrupt(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        FAST_RETURN_VECTOR => {
            smp::handle_fast_return(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        0xff => {}
        _ => halt(),
    }
}

pub fn halt() -> ! {
    loop {
        unsafe { asm!("cli; hlt", options(nomem, nostack)) };
    }
}
