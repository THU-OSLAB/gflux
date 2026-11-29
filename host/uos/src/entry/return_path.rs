//! Complete committed guest returns before exposing another notification handler.
use crate::entry::frame::InterruptFrame;
use core::arch::asm;
use gflux_abi::uos::return_path::{Registration, ReturnContext};

fn registration() -> crate::cpu::percpu::LocalGuard<'static, Option<Registration>> {
    if let Some(resident) = crate::sched::current() {
        resident.returns()
    } else {
        crate::sched::boot_returns()
    }
}

fn read<T: Default>(address: u64) -> Option<T> {
    let mut value = T::default();
    let bytes = unsafe {
        core::slice::from_raw_parts_mut(core::ptr::from_mut(&mut value).cast(), size_of::<T>())
    };
    // Registration comes from the authenticated syscall; subsequent reads
    // use its permanent per-CPU record/current-task fields, with guest stopped.
    unsafe { crate::mm::translation::copy_from_kernel_buffer(address, bytes) }.then_some(value)
}

pub fn validate_registration(config: &Registration) -> i64 {
    if config.start >= config.end || config.end - config.start > 128 * 1024 {
        return -22;
    }

    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !crate::mm::translation::user_range(config.start, config.end - config.start, false, true)
        || !crate::mm::translation::user_range(
            config.record,
            size_of::<ReturnContext>() as u64,
            true,
            false,
        )
        || !crate::mm::translation::user_range(config.current_task, 8, false, false)
    {
        return -22;
    }
    0
}

pub fn install_registration(config: Registration) {
    registration().with_mut(|slots| *slots = Some(config));
}

fn restore(frame: &mut InterruptFrame, target: &ReturnContext) {
    frame.restore_context(target);
    unsafe { asm!("wrfsbase {}", in(reg) target.fsbase, options(nostack, preserves_flags)) };
}

#[inline(always)]
pub fn assist(frame: &mut InterruptFrame) -> bool {
    if frame.cs & 3 != 3 {
        return false;
    }
    let Some(config) = registration().with(|slots| *slots) else {
        return false;
    };
    if !config.contains(frame.instruction_pointer()) {
        return false;
    }
    assist_committed(frame, config)
}

// Keep snapshot buffers and validation off the ordinary interrupt stack path.
#[inline(never)]
fn assist_committed(frame: &mut InterruptFrame, config: Registration) -> bool {
    let task = read::<u64>(config.current_task);
    let target = read::<ReturnContext>(config.record)
        .filter(|target| target.can_assist(crate::mm::tlb::current_root(), task.unwrap_or(0)));
    if let Some(target) = target {
        restore(frame, &target);
        true
    } else {
        false
    }
}

/// Explicit slow return for TF/RF and invalid-target fault attribution.
pub fn resume(frame: &mut InterruptFrame) -> Result<(), i64> {
    let config = registration().with(|slots| *slots).ok_or(-22_i64)?;
    let target = read::<ReturnContext>(config.record).ok_or(-22_i64)?;
    // This entry is an authenticated guest syscall, not an App jump into a
    // committed-return window. The trusted caller owns this ready record.
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !target.valid(
        crate::mm::tlb::current_root(),
        read::<u64>(config.current_task).unwrap_or(0),
    ) {
        return Err(-22);
    }
    restore(frame, &target);
    crate::entry::notify::resume_notifications(frame, target.enabled != 0);
    crate::entry::fault::validate_interrupt_return(frame);
    Ok(())
}
