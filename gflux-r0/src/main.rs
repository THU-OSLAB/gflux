#![no_std]
#![no_main]

use core::arch::{asm, global_asm};
use gflux_r0::abi::{
    FAULT_RETURN_VECTOR, FAULT_SUCCESS_VECTOR, MPK_APP_READY_VECTOR, NOTIFY_POLL_VECTOR,
    NOTIFY_RETURN_VECTOR, NOTIFY_SEND_VECTOR, NOTIFY_VECTOR, REGISTER_HANDLERS_VECTOR,
    SIDECAR_REQUEST_VECTOR,
};

mod serial;
mod startup;

global_asm!(include_str!("boot.S"), options(att_syntax));
global_asm!(include_str!("ap_trampoline.S"), options(att_syntax));
global_asm!(include_str!("gdt.S"), options(att_syntax));
global_asm!(include_str!("trap.S"),
    device_vector = const gflux_r0::device_irq::HARD_VECTOR,
    device_slots = const gflux_r0::device_irq::SLOTS,
    options(att_syntax));
global_asm!(include_str!("tlb.S"), options(att_syntax));
global_asm!(include_str!("user.S"), options(att_syntax));
global_asm!(
    include_str!("../../tests/r0/notification_entry.S"),
    options(att_syntax)
);

mod console;
mod cpu;
mod device_irq;
#[cfg(feature = "direct-ipi-bench")]
mod direct_ipi_bench;
mod exception;
mod gdt;
mod image;
#[cfg(feature = "ipi-path-probe")]
mod ipi_probe;
mod irq;
mod lapic;
mod mm;
mod msr;
mod pci;
mod percpu;
mod pkru;
mod service;
mod sidecar;
mod smp;
mod tlb;
mod user_gs;

pub fn initialize_devices() {
    device_irq::initialize();
    pci::initialize();
}

pub fn retire_boot_identity() {
    image::retire_boot_identity();
}

const IDT_ENTRIES: usize = 256;
const DIVIDE_ERROR_VECTOR: usize = 0;
const DEBUG_VECTOR: usize = 1;
const BREAKPOINT_VECTOR: usize = 3;
const OVERFLOW_VECTOR: usize = 4;
const INVALID_OPCODE_VECTOR: usize = 6;
const INVALID_TSS_VECTOR: usize = 10;
const SEGMENT_NOT_PRESENT_VECTOR: usize = 11;
const STACK_FAULT_VECTOR: usize = 12;
const GENERAL_PROTECTION_VECTOR: usize = 13;
const PAGE_FAULT_VECTOR: usize = 14;
const X87_ERROR_VECTOR: usize = 16;
const ALIGNMENT_CHECK_VECTOR: usize = 17;
const SIMD_ERROR_VECTOR: usize = 19;
const SPURIOUS_VECTOR: u8 = 0xff;
const KERNEL_CODE_SELECTOR: u16 = 0x08;
const IDT_PRESENT_INTERRUPT_GATE: u8 = 0x8e;
const IDT_PRESENT_DPL3_INTERRUPT_GATE: u8 = 0xee;
pub const MAX_CPUS: usize = gflux_r0::abi::GFLUX_MAX_VCPUS;
const CPUID_APIC: u32 = 1 << 9;
const CPUID_VMX: u32 = 1 << 5;
const CPUID_X2APIC: u32 = 1 << 21;
const CPUID_PKU: u32 = 1 << 3;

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
        Self::new(handler, IDT_PRESENT_INTERRUPT_GATE)
    }

    fn user_interrupt(handler: usize) -> Self {
        Self::new(handler, IDT_PRESENT_DPL3_INTERRUPT_GATE)
    }

    fn new(handler: usize, attributes: u8) -> Self {
        Self {
            offset_low: handler as u16,
            selector: KERNEL_CODE_SELECTOR,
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
    static gflux_device_irq_entries: [usize; gflux_r0::device_irq::SLOTS];
    fn gflux_page_fault_entry();
    fn gflux_divide_entry();
    fn gflux_debug_entry();
    fn gflux_breakpoint_entry();
    fn gflux_overflow_entry();
    fn gflux_invalid_opcode_entry();
    fn gflux_invalid_tss_entry();
    fn gflux_segment_entry();
    fn gflux_stack_fault_entry();
    fn gflux_protection_entry();
    fn gflux_math_entry();
    fn gflux_alignment_entry();
    fn gflux_simd_entry();
    fn gflux_sidecar_timer_entry();
    fn gflux_tlb_shootdown_entry();
    fn gflux_notify_vector_entry();
    fn gflux_fast_return_entry();
    fn gflux_fault_return_entry();
    fn gflux_fault_success_entry();
    fn gflux_register_handlers_entry();
    fn gflux_mpk_app_ready_entry();
    fn gflux_sidecar_request_entry();
    fn gflux_notify_poll_entry();
    fn gflux_notify_send_entry();
    fn gflux_service_entry();
    fn gflux_spurious_vector_entry();
}

pub fn init_idt() {
    unsafe {
        for (vector, entry) in [
            (
                DIVIDE_ERROR_VECTOR,
                gflux_divide_entry as *const () as usize,
            ),
            (DEBUG_VECTOR, gflux_debug_entry as *const () as usize),
            (
                INVALID_OPCODE_VECTOR,
                gflux_invalid_opcode_entry as *const () as usize,
            ),
            (
                INVALID_TSS_VECTOR,
                gflux_invalid_tss_entry as *const () as usize,
            ),
            (
                SEGMENT_NOT_PRESENT_VECTOR,
                gflux_segment_entry as *const () as usize,
            ),
            (
                STACK_FAULT_VECTOR,
                gflux_stack_fault_entry as *const () as usize,
            ),
            (
                GENERAL_PROTECTION_VECTOR,
                gflux_protection_entry as *const () as usize,
            ),
            (X87_ERROR_VECTOR, gflux_math_entry as *const () as usize),
            (
                ALIGNMENT_CHECK_VECTOR,
                gflux_alignment_entry as *const () as usize,
            ),
            (SIMD_ERROR_VECTOR, gflux_simd_entry as *const () as usize),
        ] {
            IDT[vector] = IdtEntry::interrupt(entry);
        }
        IDT[BREAKPOINT_VECTOR] =
            IdtEntry::user_interrupt(gflux_breakpoint_entry as *const () as usize);
        IDT[OVERFLOW_VECTOR] = IdtEntry::user_interrupt(gflux_overflow_entry as *const () as usize);
        IDT[PAGE_FAULT_VECTOR] = IdtEntry::interrupt(gflux_page_fault_entry as *const () as usize);
        IDT[usize::from(sidecar::TIMER_VECTOR)] =
            IdtEntry::interrupt(gflux_sidecar_timer_entry as *const () as usize);
        IDT[usize::from(smp::TLB_SHOOTDOWN_VECTOR)] =
            IdtEntry::interrupt(gflux_tlb_shootdown_entry as *const () as usize);
        IDT[usize::from(NOTIFY_VECTOR)] =
            IdtEntry::interrupt(gflux_notify_vector_entry as *const () as usize);
        IDT[usize::from(NOTIFY_RETURN_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fast_return_entry as *const () as usize);
        IDT[usize::from(FAULT_RETURN_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fault_return_entry as *const () as usize);
        IDT[usize::from(FAULT_SUCCESS_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fault_success_entry as *const () as usize);
        IDT[usize::from(REGISTER_HANDLERS_VECTOR)] =
            IdtEntry::user_interrupt(gflux_register_handlers_entry as *const () as usize);
        IDT[usize::from(MPK_APP_READY_VECTOR)] =
            IdtEntry::user_interrupt(gflux_mpk_app_ready_entry as *const () as usize);
        IDT[usize::from(SIDECAR_REQUEST_VECTOR)] =
            IdtEntry::user_interrupt(gflux_sidecar_request_entry as *const () as usize);
        IDT[usize::from(NOTIFY_POLL_VECTOR)] =
            IdtEntry::user_interrupt(gflux_notify_poll_entry as *const () as usize);
        IDT[usize::from(NOTIFY_SEND_VECTOR)] =
            IdtEntry::user_interrupt(gflux_notify_send_entry as *const () as usize);
        IDT[usize::from(gflux_r0::abi::SERVICE_VECTOR)] =
            IdtEntry::user_interrupt(gflux_service_entry as *const () as usize);
        IDT[usize::from(SPURIOUS_VECTOR)] =
            IdtEntry::interrupt(gflux_spurious_vector_entry as *const () as usize);
        for (slot, entry) in gflux_device_irq_entries.iter().enumerate() {
            IDT[usize::from(gflux_r0::device_irq::HARD_VECTOR) + slot] =
                IdtEntry::interrupt(*entry);
        }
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
        apic: leaf1.edx & CPUID_APIC != 0,
        x2apic: leaf1.ecx & CPUID_X2APIC != 0,
        vmx: leaf1.ecx & CPUID_VMX != 0,
        pku: leaf7.ecx & CPUID_PKU != 0,
    }
}

pub fn bring_up_aps() -> (u8, u8) {
    smp::bring_up_aps()
}

pub fn enable_mpk() -> bool {
    pkru::enable()
}

pub fn address_space_self_test() -> tlb::TlbCapabilities {
    tlb::self_test()
}

pub fn ipi_self_test(online: u8, bsp_id: u8) {
    smp::ipi_self_test(online, bsp_id);
}

pub fn benchmark_ipi(online: u8, bsp_id: u8) {
    smp::benchmark_ipi(online, bsp_id);
}

pub fn pending_notification_self_test(online: u8, bsp_id: u8) {
    smp::pending_notification_self_test(online, bsp_id);
}

pub fn irq_enable_self_test(online: u8, bsp_id: u8) {
    smp::irq_enable_self_test(online, bsp_id);
}

pub fn notification_send_self_test(worker_mask: u64) {
    smp::notification_send_self_test(worker_mask);
}

pub fn page_fault_self_test(online: u8, bsp_id: u8) {
    smp::page_fault_self_test(online, bsp_id);
}

pub fn tlb_shootdown_self_test(online: u8, bsp_id: u8) {
    smp::tlb_shootdown_self_test(online, bsp_id);
}

pub fn cooperative_tlb_self_test(online: u8, bsp_id: u8) {
    smp::cooperative_tlb_self_test(online, bsp_id);
}

pub fn mpk_return_self_test(online: u8, bsp_id: u8) {
    smp::mpk_return_self_test(online, bsp_id);
}

pub fn initialize_sidecar() -> u64 {
    sidecar::initialize()
}

pub fn initialize_core_pool(bsp_id: u8) -> u64 {
    let lease = sidecar::initialize_core_pool(smp::online_mask(), bsp_id);
    smp::bind_notification_lease(lease);
    lease.cores
}

pub fn verify_worker_mailbox(worker_mask: u64) -> u64 {
    sidecar::verify_worker_mailbox(worker_mask)
}

pub fn run_sidecar() -> ! {
    sidecar::run()
}

pub fn load_linux_image(multiboot_info: u32) -> Option<u64> {
    unsafe { image::load_multiboot_module(multiboot_info) }
}

pub fn start_linux(entry: u64, worker_mask: u64) {
    let info = unsafe { image::prepare_runtime(worker_mask.count_ones()) };
    smp::start_linux(entry, info, worker_mask);
}

#[unsafe(no_mangle)]
extern "C" fn gflux_interrupt(vector: u64, _frame: *const u64) {
    match vector as u8 {
        sidecar::TIMER_VECTOR => sidecar::handle_timer_interrupt(),
        smp::TLB_SHOOTDOWN_VECTOR => smp::handle_tlb_interrupt(),
        NOTIFY_VECTOR => {
            smp::handle_notify_interrupt(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        NOTIFY_RETURN_VECTOR => {
            smp::handle_fast_return(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        FAULT_RETURN_VECTOR => {
            smp::handle_fault_return(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        FAULT_SUCCESS_VECTOR => {
            smp::handle_fault_success(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        REGISTER_HANDLERS_VECTOR => {
            smp::handle_handler_registration(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        MPK_APP_READY_VECTOR => {
            smp::handle_mpk_app_ready(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        SIDECAR_REQUEST_VECTOR => {
            smp::handle_sidecar_request(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        NOTIFY_POLL_VECTOR => {
            smp::handle_notify_poll(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        NOTIFY_SEND_VECTOR => {
            smp::handle_notify_send(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        gflux_r0::abi::SERVICE_VECTOR => {
            service::handle(_frame.cast::<smp::InterruptFrame>().cast_mut())
        }
        SPURIOUS_VECTOR => {}
        vector if device_irq::handles(vector) => device_irq::interrupt(vector),
        _ => halt(),
    }
    smp::validate_interrupt_return(_frame.cast::<smp::InterruptFrame>().cast_mut());
    #[cfg(feature = "direct-ipi-bench")]
    if vector as u8 == NOTIFY_VECTOR {
        smp::mark_direct_ipi_r0_exit();
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_exception(vector: u64, address: u64, frame: *mut smp::PageFaultFrame) {
    smp::handle_exception(vector, address, frame);
}

pub fn halt() -> ! {
    loop {
        unsafe { asm!("cli; hlt", options(nomem, nostack)) };
    }
}
