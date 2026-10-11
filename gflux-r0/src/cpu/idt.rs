//! IDT construction and x86 interrupt/exception dispatch.
use crate::abi::{
    FAULT_RETURN_VECTOR, FAULT_SUCCESS_VECTOR, MPK_APP_READY_VECTOR, NOTIFY_RETURN_VECTOR,
    NOTIFY_VECTOR, SIDECAR_REQUEST_VECTOR,
};
use crate::{cpu::smp, entry::return_path, io::device_irq, sidecar};
use core::arch::asm;
const IDT_ENTRIES: usize = 256;
const DIVIDE_ERROR_VECTOR: usize = 0;
const DEBUG_VECTOR: usize = 1;
const BREAKPOINT_VECTOR: usize = 3;
const OVERFLOW_VECTOR: usize = 4;
const INVALID_OPCODE_VECTOR: usize = 6;
const INVALID_TSS_VECTOR: usize = 10;
const SEGMENT_NOT_PRESENT_VECTOR: usize = 11;
const STACK_FAULT_VECTOR: usize = 12;
pub(crate) const GENERAL_PROTECTION_VECTOR: usize = 13;
pub(crate) const PAGE_FAULT_VECTOR: usize = 14;
const X87_ERROR_VECTOR: usize = 16;
const ALIGNMENT_CHECK_VECTOR: usize = 17;
const SIMD_ERROR_VECTOR: usize = 19;
const SPURIOUS_VECTOR: u8 = 0xff;
const KERNEL_CODE_SELECTOR: u16 = 0x08;
const IDT_PRESENT_INTERRUPT_GATE: u8 = 0x8e;
const IDT_PRESENT_DPL3_INTERRUPT_GATE: u8 = 0xee;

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
    static gflux_device_irq_entries: [usize; crate::io::irq_routes::SLOTS];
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
    fn gflux_mpk_app_ready_entry();
    fn gflux_sidecar_request_entry();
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
        IDT[usize::from(sidecar::timer::VECTOR)] =
            IdtEntry::interrupt(gflux_sidecar_timer_entry as *const () as usize);
        IDT[usize::from(crate::mm::shootdown::VECTOR)] =
            IdtEntry::interrupt(gflux_tlb_shootdown_entry as *const () as usize);
        IDT[usize::from(NOTIFY_VECTOR)] =
            IdtEntry::interrupt(gflux_notify_vector_entry as *const () as usize);
        IDT[usize::from(NOTIFY_RETURN_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fast_return_entry as *const () as usize);
        IDT[usize::from(FAULT_RETURN_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fault_return_entry as *const () as usize);
        IDT[usize::from(FAULT_SUCCESS_VECTOR)] =
            IdtEntry::user_interrupt(gflux_fault_success_entry as *const () as usize);
        IDT[usize::from(MPK_APP_READY_VECTOR)] =
            IdtEntry::user_interrupt(gflux_mpk_app_ready_entry as *const () as usize);
        IDT[usize::from(SIDECAR_REQUEST_VECTOR)] =
            IdtEntry::user_interrupt(gflux_sidecar_request_entry as *const () as usize);
        IDT[usize::from(SPURIOUS_VECTOR)] =
            IdtEntry::interrupt(gflux_spurious_vector_entry as *const () as usize);
        for (slot, entry) in gflux_device_irq_entries.iter().enumerate() {
            IDT[usize::from(crate::io::irq_routes::HARD_VECTOR) + slot] =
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

#[unsafe(no_mangle)]
extern "C" fn gflux_interrupt(vector: u64, _frame: *const u64) {
    return_path::assist(unsafe {
        &mut *_frame
            .cast::<crate::entry::frame::InterruptFrame>()
            .cast_mut()
    });
    match vector as u8 {
        sidecar::timer::VECTOR => sidecar::timer::handle_timer_interrupt(),
        crate::mm::shootdown::VECTOR => crate::mm::shootdown::handle_tlb_interrupt(),
        NOTIFY_VECTOR => crate::entry::notify::handle_notify_interrupt(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        NOTIFY_RETURN_VECTOR => crate::entry::notify::handle_fast_return(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        FAULT_RETURN_VECTOR => smp::handle_fault_return(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        FAULT_SUCCESS_VECTOR => smp::handle_fault_success(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        MPK_APP_READY_VECTOR => smp::handle_mpk_app_ready(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        SIDECAR_REQUEST_VECTOR => smp::handle_sidecar_request(
            _frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut(),
        ),
        SPURIOUS_VECTOR => {}
        vector if device_irq::handles(vector) => device_irq::interrupt(vector, unsafe {
            &mut *_frame
                .cast::<crate::entry::frame::InterruptFrame>()
                .cast_mut()
        }),
        _ => crate::halt(),
    }
    smp::validate_interrupt_return(
        _frame
            .cast::<crate::entry::frame::InterruptFrame>()
            .cast_mut(),
    );
    #[cfg(feature = "ipi-bench")]
    if vector as u8 == NOTIFY_VECTOR {
        crate::entry::notify::mark_ipi_bench_r0_exit();
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_exception(
    vector: u64,
    address: u64,
    frame: *mut crate::entry::frame::PageFaultFrame,
) {
    smp::handle_exception(vector, address, frame);
}
