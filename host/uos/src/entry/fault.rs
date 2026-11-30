//! Application and guest-kernel exceptions after the switcher's IDT entry.
use gflux_abi::linux::switcher::{EXIT_EXCEPTION, EXIT_KERNEL_EXCEPTION};

use super::frame::{GeneralRegisters, PageFaultFrame};
use crate::cpu::switcher::{self, AddressWidth, Exit};

/// Hardware exceptions. The switcher's IDT stubs call this after SWAPGS, with
/// a zero error word for vectors that do not push one.
#[unsafe(no_mangle)]
extern "C" fn gflux_exception(vector: u64, address: u64, frame: &mut PageFaultFrame) {
    if !frame.ret.is_guest() {
        crate::println!(
            "[gflux-uos] fatal host exception: processor={} vector={} address={:#x} error={:#x} ip={:#x}",
            crate::cpu::smp::local_state().id(),
            vector,
            address,
            frame.error,
            frame.ret.rip
        );
        crate::halt();
    }
    if switcher::in_app() {
        switcher::stop_app(
            &mut frame.gpr,
            &mut frame.ret,
            u64::MAX,
            Exit {
                reason: EXIT_EXCEPTION,
                vector,
                error: frame.error,
                address,
            },
        );
        return;
    }
    let regs = frame.gpr.capture(frame.ret, u64::MAX);
    let width = AddressWidth::active();
    let Some(stack) = width.extend(regs.sp).checked_sub(size_of_val(&regs) as u64) else {
        crate::entry::notify::stop_current_cpu(1);
    };
    let (ip, cookie) = switcher::kernel_exception(
        regs,
        Exit {
            reason: EXIT_KERNEL_EXCEPTION,
            vector,
            error: frame.error,
            address,
        },
    );
    frame.gpr = GeneralRegisters {
        rsi: cookie,
        ..GeneralRegisters::default()
    };
    frame.ret = width.guest_return(ip, stack, 0);
}
