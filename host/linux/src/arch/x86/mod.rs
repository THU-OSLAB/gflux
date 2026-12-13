use core::arch::{asm, global_asm};
use core::ffi::c_void;

global_asm!(include_str!("context.S"), options(att_syntax));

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
    /// # Safety
    /// `context` must be writable and outlive the call; entry must leave with it.
    pub fn gflux_enter_kernel(
        context: *mut ExitContext,
        entry: unsafe extern "C" fn(*mut c_void),
        argument: *mut c_void,
    );
    /// # Safety
    /// `context` must hold the frame saved by gflux_enter_kernel on this stack.
    pub fn gflux_leave_kernel(context: *mut ExitContext) -> !;
}

pub fn tls() -> usize {
    let value;
    unsafe {
        asm!("rdfsbase {}", out(reg) value, options(nostack, preserves_flags));
    }
    value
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
