pub(crate) mod rewrite;

use core::arch::{asm, global_asm};
use core::ffi::c_void;

global_asm!(include_str!("context.S"), options(att_syntax));
global_asm!(include_str!("signal.S"), options(att_syntax));

#[repr(C)]
#[derive(Default)]
pub struct ExitContext {
    rbx: usize,
    rbp: usize,
    r12: usize,
    r13: usize,
    r14: usize,
    r15: usize,
    stack: usize,
    reserved: usize,
    pub host_tls: usize,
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
        asm!("rdfsbase {}", out(reg) value, options(nostack, preserves_flags));
    }
    value
}

/// # Safety
/// PKU must be supported and enabled by the host.
pub unsafe fn read_rights() -> u32 {
    let rights;
    unsafe {
        asm!("rdpkru", in("ecx") 0u32, out("eax") rights, out("edx") _,
             options(nostack, preserves_flags));
    }
    rights
}

/// # Safety
/// PKU must be enabled; the new rights must allow the active stack and data.
pub unsafe fn write_rights(rights: u32) {
    unsafe {
        asm!("wrpkru", "lfence", in("eax") rights, in("ecx") 0u32, in("edx") 0u32,
             options(nostack, preserves_flags));
    }
}

/// # Safety
/// Native UINTR ownership and CPU capability must have been established.
pub unsafe fn enable_notifications() {
    unsafe {
        asm!("stui", options(nostack));
    }
}

/// # Safety
/// The current CPU must have native UINTR enabled by its host module.
pub unsafe fn disable_notifications() {
    unsafe {
        asm!("clui", options(nostack));
    }
}

/// # Safety
/// The index names a live entry in the current thread's native UITT table.
pub unsafe fn notify(index: usize) {
    unsafe {
        asm!("senduipi {}", in(reg) index, options(nostack));
    }
}

const _: () = assert!(core::mem::offset_of!(ExitContext, stack) == 48);
const _: () = assert!(core::mem::offset_of!(ExitContext, host_tls) == 64);

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};

    struct Call {
        context: *mut ExitContext,
        progress: AtomicUsize,
    }

    unsafe extern "C" fn leave(argument: *mut c_void) {
        let call = unsafe { &*(argument as *const Call) };
        call.progress.store(1, Ordering::Release);
        unsafe {
            gflux_leave_kernel(call.context);
        }
    }

    #[test]
    fn nonlocal_exit_returns_to_the_rust_caller_without_unwinding() {
        let mut context = ExitContext::default();
        let call = Call {
            context: &mut context,
            progress: AtomicUsize::new(0),
        };
        unsafe {
            gflux_enter_kernel(&mut context, leave, &call as *const _ as *mut c_void);
        }
        assert_eq!(call.progress.load(Ordering::Acquire), 1);
    }
}
