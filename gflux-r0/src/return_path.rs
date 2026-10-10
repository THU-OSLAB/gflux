//! Complete committed R3 returns before exposing another notification handler.
use crate::smp::InterruptFrame;
use core::arch::asm;
use core::sync::atomic::{AtomicU8, Ordering};
use gflux_r0::return_path::{Registration, ReturnContext};

crate::percpu::def_percpu! { static REGISTRATION:Option<Registration>=None; }

fn registration() -> crate::percpu::LocalGuard<'static, Option<Registration>> {
    if let Some(resident) = crate::residency::current() {
        unsafe { resident.returns.access() }
    } else {
        REGISTRATION.access()
    }
}

// Cross-CPU boot-test evidence only; this never authorizes a return or changes
// the recovery path. The assembly injects each phase through the ordinary gate.
static OBSERVED_PROBES: AtomicU8 = AtomicU8::new(0);

pub fn record_probe(phase: u64) {
    if !(1..=5).contains(&phase) {
        return;
    }
    let bit = 1 << (phase - 1);
    let old = OBSERVED_PROBES.fetch_or(bit, Ordering::Relaxed);
    if old != 31 && old | bit == 31 {
        crate::println!("[gflux-r0] local return windows passed: phases=5 complete_context=1");
    }
}

fn read<T: Default>(address: u64) -> Option<T> {
    let mut value = T::default();
    let bytes = unsafe {
        core::slice::from_raw_parts_mut(core::ptr::from_mut(&mut value).cast(), size_of::<T>())
    };
    // Registration comes from the authenticated syscall; subsequent reads
    // use its permanent per-CPU record/current-task fields, with R3 stopped.
    unsafe { crate::image::copy_from_kernel_buffer(address, bytes) }.then_some(value)
}

pub fn validate_registration(config: &Registration) -> i64 {
    if config.start >= config.end || config.end - config.start > 128 * 1024 {
        return -22;
    }
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !crate::image::user_range(config.start, config.end - config.start, false, true)
        || !crate::image::user_range(
            config.record,
            size_of::<ReturnContext>() as u64,
            true,
            false,
        )
        || !crate::image::user_range(config.current_task, 8, false, false)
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
    let Ok(pkru) = crate::pkru::enter_r0_domain() else {
        return false;
    };
    let task = read::<u64>(config.current_task);
    let target = read::<ReturnContext>(config.record).filter(|target| {
        target.can_assist(
            crate::tlb::current_root(),
            task.unwrap_or(0),
            pkru,
            crate::smp::linux_mpk_filter(),
        )
    });
    if let Some(target) = target {
        restore(frame, &target);
        // This is an interrupt-return path, not a logging context. Even a
        // once-per-CPU serial message adds port-I/O exits and holds IF clear.
        // Deterministic window probes report separately after their checks.
        assert!(crate::pkru::restore_domain(target.pkru as u32));
        true
    } else {
        assert!(crate::pkru::restore_domain(pkru));
        false
    }
}

/// Explicit slow return for TF/RF and invalid-target fault attribution.
pub fn resume(frame: &mut InterruptFrame) -> Result<(), i64> {
    let config = registration().with(|slots| *slots).ok_or(-22_i64)?;
    let target = read::<ReturnContext>(config.record).ok_or(-22_i64)?;
    // This entry is an authenticated R3 syscall, not an App jump into a
    // committed-return window. The trusted caller owns this ready record.
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !target.valid(
        crate::tlb::current_root(),
        read::<u64>(config.current_task).unwrap_or(0),
    ) {
        return Err(-22);
    }
    restore(frame, &target);
    crate::smp::resume_notifications(frame, target.pkru as u32, target.enabled != 0);
    crate::smp::validate_interrupt_return(frame);
    Ok(())
}
