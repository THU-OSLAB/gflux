//! Application faults and guest exception delivery.
use crate::cpu::smp::{local_registration, local_state};
use crate::entry::frame::{InterruptFrame, PageFaultFrame};
use crate::instance::cpu::Endpoint;
use core::arch::asm;
use gflux_abi::uos::context::{self, GuestContext};

/// Hardware exceptions from Linux are already copied onto the current task's
/// stack before CPL3 is entered. No host fault-return slot must survive a sleep.
#[unsafe(no_mangle)]
extern "C" fn gflux_exception(vector: u64, address: u64, frame: *mut PageFaultFrame) {
    let local = local_state();
    let frame = unsafe { &mut *frame };
    if vector == crate::cpu::idt::PAGE_FAULT_VECTOR as u64
        && local.active()
        && crate::instance::image::pages::resolve_fault(address, frame.error)
    {
        return;
    }
    if local.active() && frame.cs & 3 == 3 {
        if deliver_linux_exception(local, vector, address, frame) {
            return;
        }
        crate::println!(
            "[gflux-uos] rejected Linux exception context: vector={} ip={:#x} sp={:#x}",
            vector,
            frame.rip,
            frame.rsp
        );
        crate::entry::notify::stop_cpu(local, 1);
    }
    crate::println!(
        "[gflux-uos] fatal exception: cpu={} vector={} address={:#x} error={:#x} ip={:#x}",
        local.id(),
        vector,
        address,
        frame.error,
        frame.rip
    );
    crate::halt();
}

fn deliver_linux_exception(
    local: &Endpoint,
    vector: u64,
    address: u64,
    frame: &mut PageFaultFrame,
) -> bool {
    let Some(config) = local_registration().with(|state| state.exceptions) else {
        return false;
    };
    let Some((stack_top, in_kernel)) = crate::entry::exception::read_stack_state(&config) else {
        return false;
    };
    let Some(placement) = config.stack_placement(stack_top) else {
        return false;
    };
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    let stack_bottom = placement.call_stack - context::ENTRY_HEADROOM;
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !crate::mm::translation::user_range(config.handler, 1, false, true)
        || !crate::mm::translation::user_range(
            stack_bottom,
            placement.context + size_of::<GuestContext>() as u64 - stack_bottom,
            true,
            false,
        )
    {
        return false;
    }

    let interrupted_state = local.notify().disable_snapshot();
    let fsbase: u64;
    unsafe { asm!("rdfsbase {}", out(reg) fsbase, options(nomem, nostack, preserves_flags)) };
    let context = GuestContext {
        gprs: [
            frame.r15, frame.r14, frame.r13, frame.r12, frame.r11, frame.r10, frame.r9, frame.r8,
            frame.rdi, frame.rsi, frame.rbp, frame.rbx, frame.rdx, frame.rcx, frame.rax,
        ],
        rip: frame.rip,
        rflags: frame.rflags,
        rsp: frame.rsp,
        fsbase,
        vector,
        address,
        error: frame.error,
        software_flags: if in_kernel { context::IN_KERNEL } else { 0 }
            | if interrupted_state & gflux_abi::uos::abi::NOTIFY_ENABLED != 0 {
                context::SOFT_IRQ_ENABLED
            } else {
                0
            }
            | if vector == 14 && crate::cpu::local_pf_rf_safe() {
                context::LOCAL_PF_RF_SAFE
            } else {
                0
            },
        ..GuestContext::empty()
    };
    if !crate::entry::exception::write_context(placement.context, &context)
        || !unsafe {
            crate::mm::translation::copy_to_kernel_buffer(
                placement.call_stack,
                &0_u64.to_le_bytes(),
            )
        }
    {
        return false;
    }

    frame.rdi = placement.context;
    frame.rsi = placement.xstate;
    frame.rip = config.handler;
    frame.rsp = placement.call_stack;
    frame.cs = crate::cpu::gdt::USER_CODE_SELECTOR;
    frame.ss = crate::cpu::gdt::USER_DATA_SELECTOR;
    frame.rflags = context::RFLAGS_FIXED | context::RFLAGS_IF;
    crate::entry::notify::restore_linux_gs();

    true
}

/// Do not let an invalid user RSP/NT flag turn the common IRET into a CPL0
/// #SS/#GP. Deliver that return failure as a Linux #GP on its protected stack.
pub fn validate_interrupt_return(frame: *mut InterruptFrame) {
    let frame = unsafe { &mut *frame };
    let local = local_state();
    if frame.cs & 3 != 3
        || !local.active()
        || (context::canonical(frame.rip)
            && context::canonical(frame.rsp)
            && frame.rflags & !context::USER_RFLAGS_MASK == 0)
    {
        return;
    }
    let mut fault = PageFaultFrame {
        r15: frame.r15,
        r14: frame.r14,
        r13: frame.r13,
        r12: frame.r12,
        r11: frame.r11,
        r10: frame.r10,
        r9: frame.r9,
        r8: frame.r8,
        rdi: frame.rdi,
        rsi: frame.rsi,
        rbp: frame.rbp,
        rbx: frame.rbx,
        rdx: frame.rdx,
        rcx: frame.rcx,
        rax: frame.rax,
        error: 0,
        rip: frame.rip,
        cs: frame.cs,
        rflags: frame.rflags & context::USER_RFLAGS_MASK,
        rsp: frame.rsp,
        ss: frame.ss,
    };
    if deliver_linux_exception(
        local,
        crate::cpu::idt::GENERAL_PROTECTION_VECTOR as u64,
        0,
        &mut fault,
    ) {
        frame.rdi = fault.rdi;
        frame.rsi = fault.rsi;
        frame.rip = fault.rip;
        frame.rsp = fault.rsp;
        frame.rflags = fault.rflags;
        frame.cs = fault.cs;
        frame.ss = fault.ss;
        return;
    }
    crate::entry::notify::stop_cpu(local, 1);
}

const _: () = assert!(
    core::mem::offset_of!(InterruptFrame, rip) == context::GENERAL_REGISTERS * size_of::<u64>()
);
const _: () = assert!(
    core::mem::offset_of!(PageFaultFrame, error) == context::GENERAL_REGISTERS * size_of::<u64>()
);
