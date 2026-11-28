use core::arch::{asm, global_asm};
use core::ffi::c_void;

global_asm!(include_str!("context.S"));
global_asm!(include_str!("signal.S"));

#[repr(C)]
#[derive(Default)]
pub struct ExitContext {
    registers: [usize; 12],
    stack: usize,
    return_address: usize,
    pub host_gp: usize,
    pub host_tls: usize,
    floating: [u64; 12],
    status: usize,
}

unsafe extern "C" {
    pub fn gflux_enter_kernel(
        context: *mut ExitContext,
        entry: unsafe extern "C" fn(*mut c_void),
        argument: *mut c_void,
    );
    pub fn gflux_leave_kernel(context: *mut ExitContext) -> !;
}

pub fn tls() -> usize {
    let value;
    unsafe {
        asm!("mv {}, tp", out(reg) value, options(nostack, preserves_flags));
    }
    value
}

pub fn gp() -> usize {
    let value;
    unsafe {
        asm!("mv {}, gp", out(reg) value, options(nostack, preserves_flags));
    }
    value
}

/// # Safety
/// The native kernel installed the current user-interrupt/MPK context.
pub unsafe fn disable_notifications() {
    unsafe {
        asm!("csrci 0x000, 1", options(nostack));
    }
}

/// Kernel startup enables UIE after its per-CPU state has become valid.
/// # Safety
/// The next operation enters the registered LibOS CPU.
pub unsafe fn enable_notifications() {}

const _: () = assert!(core::mem::offset_of!(ExitContext, floating) == 128);
const _: () = assert!(core::mem::offset_of!(ExitContext, status) == 224);
