//! Complete committed R3 returns before exposing another notification handler.
use crate::smp::InterruptFrame;
use core::arch::asm;
use core::sync::atomic::{AtomicU8, Ordering};
use gflux_r0::return_path::{Registration, ReturnContext};

crate::percpu::def_percpu! { static REGISTRATION: Option<Registration> = None; }
crate::percpu::def_percpu! { static ASSISTS: u64 = 0; }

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
    crate::image::copy_from_kernel_buffer(address, bytes).then_some(value)
}

pub fn register(address: u64) -> i64 {
    let Some(config) = read::<Registration>(address) else {
        return -22;
    };
    if config.start >= config.end
        || config.end - config.start > 128 * 1024
        || !crate::image::user_range(config.start, config.end - config.start, false, true)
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
    REGISTRATION.access().with_mut(|slot| *slot = Some(config));
    0
}

fn snapshot(config: Registration) -> Option<ReturnContext> {
    let target = read::<ReturnContext>(config.record)?;
    let task = read::<u64>(config.current_task)?;
    target
        .valid(crate::tlb::current_root(), task)
        .then_some(target)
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
    let Some(config) = REGISTRATION.access().with(|slot| *slot) else {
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
    let target = snapshot(config).filter(|target| {
        target.can_assist(
            crate::tlb::current_root(),
            target.task,
            pkru,
            crate::smp::linux_mpk_filter(),
        )
    });
    if let Some(target) = target {
        restore(frame, &target);
        let first = ASSISTS.access().with_mut(|count| {
            *count += 1;
            *count == 1
        });
        if first {
            crate::println!(
                "[gflux-r0] local return assist: complete_context=1 cpu={} target_pkru={:#x}",
                crate::smp::syscall_state().id(),
                target.pkru
            );
        }
        assert!(crate::pkru::restore_domain(target.pkru as u32));
        true
    } else {
        assert!(crate::pkru::restore_domain(pkru));
        false
    }
}

/// Explicit slow return for TF/RF and invalid-target fault attribution.
pub fn resume(frame: &mut InterruptFrame) -> Result<(), i64> {
    let config = REGISTRATION.access().with(|slot| *slot).ok_or(-22_i64)?;
    let Some(target) = snapshot(config) else {
        if let Some(target) = read::<ReturnContext>(config.record) {
            crate::println!(
                "[gflux-r0] rejected context resume: saved_root={:#x} actual_root={:#x} saved_task={:#x} actual_task={:#x} flags={:#x}",
                target.root,
                crate::tlb::current_root(),
                target.task,
                read::<u64>(config.current_task).unwrap_or(0),
                target.flags
            );
        }
        return Err(-22);
    };
    restore(frame, &target);
    crate::smp::resume_notifications(frame, target.pkru as u32, target.enabled != 0);
    crate::smp::validate_interrupt_return(frame);
    Ok(())
}
