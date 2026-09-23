//! Authorized R3 service-gate dispatch. Worker state owns storage/lifecycle;
//! this module borrows that storage and routes operations to their owners.
use crate::smp::InterruptFrame;
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use gflux_r0::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, PATH_COUNTER_COUNT};
use gflux_r0::context;
use gflux_r0::mpk::GFLUX_KERNEL_PKRU;
use gflux_r0::timer::DeadlineTimer;

/// A borrowed view of this worker's authoritative state, never a second copy.
/// Keep the physical per-CPU layout and all publication orderings in SMP.
pub(super) struct LocalState<'a> {
    pub(super) cpu_id: &'a AtomicU64,
    pub(super) lease_owner: &'a AtomicU64,
    pub(super) linux_active: &'a AtomicU64,
    pub(super) linux_gs_base: &'a AtomicU64,
    pub(super) timer: &'a DeadlineTimer,
    pub(super) linux_timer_logged: &'a AtomicBool,
    pub(super) linux_paths: &'a [AtomicU64; PATH_COUNTER_COUNT],
    pub(super) exceptions: &'a crate::exception::Registration,
}

impl LocalState<'_> {
    fn id(&self) -> usize {
        self.cpu_id.load(Ordering::Relaxed) as usize
    }
}

pub(super) fn handle(frame: *mut InterruptFrame) {
    use gflux_r0::abi::{
        SERVICE_ABORT, SERVICE_CONTEXT_RESUME, SERVICE_EXCEPTION_REGISTER, SERVICE_MM_CREATE,
        SERVICE_MM_DESTROY, SERVICE_MM_INVALIDATE, SERVICE_MM_SWITCH, SERVICE_PRINT,
        SERVICE_SET_GSBASE, SERVICE_TIMER, SERVICE_UNSUPPORTED_HOST,
    };
    use gflux_r0::abi::{
        SERVICE_CONSOLE_NOTIFY, SERVICE_CONSOLE_READ, SERVICE_CONSOLE_WRITE, SERVICE_MM_ROOT,
        SERVICE_PATH_COUNTERS,
    };
    let local = crate::smp::service_state();
    let frame = unsafe { &mut *frame };
    if frame.cs & 3 != 3 || local.linux_active.load(Ordering::Acquire) == 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let Ok(original_pkru) = crate::pkru::enter_r0_domain() else {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    };
    if original_pkru != GFLUX_KERNEL_PKRU {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        assert!(crate::pkru::restore_domain(original_pkru));
        return;
    }
    let owner = local.lease_owner.load(Ordering::Acquire);
    let vcpu = local.id() as u8;
    crate::smp::count_local_path(&local.linux_paths[gflux_r0::abi::PATH_SERVICES]);
    let counter = match frame.rax {
        SERVICE_CONTEXT_RESUME => Some(gflux_r0::abi::PATH_CONTEXT_RESUME),
        SERVICE_MM_INVALIDATE => Some(gflux_r0::abi::PATH_MM_FENCES),
        SERVICE_MM_SWITCH => Some(gflux_r0::abi::PATH_MM_SWITCHES),
        SERVICE_TIMER => Some(gflux_r0::abi::PATH_TIMER_SERVICES),
        _ => None,
    };
    if let Some(counter) = counter {
        crate::smp::count_local_path(&local.linux_paths[counter]);
    }
    match frame.rax {
        gflux_r0::abi::SERVICE_MSIX_CHECK..=gflux_r0::abi::SERVICE_IRQ_MESSAGE => {
            frame.rax =
                crate::device_irq::service(frame.rax, frame.rdi, frame.rsi, frame.rdx, vcpu) as u64;
        }
        gflux_r0::abi::SERVICE_MMIO_CHECK => {
            frame.rax = crate::pci::check_mmio(frame.rdi, frame.rsi) as u64;
        }
        gflux_r0::abi::SERVICE_PCI_READ | gflux_r0::abi::SERVICE_PCI_WRITE => {
            frame.rax = crate::pci::service(
                frame.rax == gflux_r0::abi::SERVICE_PCI_WRITE,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64;
        }
        SERVICE_CONSOLE_NOTIFY | SERVICE_CONSOLE_READ | SERVICE_CONSOLE_WRITE => {
            frame.rax = crate::console::service(frame.rax, frame.rdi, frame.rsi, vcpu) as u64;
        }
        SERVICE_PATH_COUNTERS => {
            let counters = local
                .linux_paths
                .each_ref()
                .map(|c| c.load(Ordering::Relaxed));
            let bytes = unsafe {
                core::slice::from_raw_parts(counters.as_ptr().cast(), size_of_val(&counters))
            };
            // Keep the original 14-counter prefix available to older R3s.
            let length = frame.rsi as usize;
            let valid_length = length == bytes.len()
                || length == gflux_r0::abi::PATH_COUNTER_COUNT_V1 * size_of::<u64>();
            frame.rax = if valid_length
                && crate::image::copy_to_kernel_buffer(frame.rdi, &bytes[..length])
            {
                0
            } else {
                GATE_INVALID_ARGUMENT as u64
            };
        }
        SERVICE_PRINT => {
            let mut buffer = [0_u8; 4096];
            if frame.rsi == 0 {
                frame.rax = 0;
            } else if frame.rsi <= buffer.len() as u64
                && crate::image::copy_from_kernel_buffer(
                    frame.rdi,
                    &mut buffer[..frame.rsi as usize],
                )
            {
                crate::serial::write_bytes(&buffer[..frame.rsi as usize]);
                frame.rax = frame.rsi;
            } else {
                frame.rax = (-14_i64) as u64;
            }
        }
        SERVICE_ABORT => {
            crate::smp::stop_current_linux_worker(frame.rdi);
        }
        SERVICE_UNSUPPORTED_HOST => {
            crate::println!(
                "[gflux-r0] unsupported Linux host operation: nr={} arg1={:#x} arg2={:#x}",
                frame.rdi,
                frame.rsi,
                frame.rdx
            );
            frame.rax = (-38_i64) as u64;
        }
        SERVICE_TIMER => {
            if frame.rdi == u64::MAX {
                let claimed = local.timer.claim();
                frame.rax = u64::from(claimed);
                if claimed
                    && !local.linux_timer_logged.load(Ordering::Relaxed)
                    && local
                        .linux_timer_logged
                        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
                        .is_ok()
                {
                    crate::println!(
                        "[gflux-r0] Linux timer delivery acknowledged: vcpu={}",
                        local.id()
                    );
                }
            } else {
                let ticks = (u128::from(frame.rdi) * u128::from(crate::image::runtime_tsc_hz()))
                    .div_ceil(1_000_000_000);
                let armed = u64::try_from(ticks)
                    .is_ok_and(|delta| local.timer.arm(crate::cpu::tsc(), delta));
                frame.rax = if armed {
                    0
                } else {
                    GATE_INVALID_ARGUMENT as u64
                };
            }
        }
        SERVICE_MM_CREATE => frame.rax = crate::mm::create(owner, frame.rdi, frame.rsi) as u64,
        SERVICE_MM_DESTROY => frame.rax = crate::mm::destroy(owner, frame.rdi) as u64,
        SERVICE_MM_SWITCH => frame.rax = crate::mm::switch(owner, vcpu, frame.rdi) as u64,
        SERVICE_MM_ROOT => frame.rax = crate::mm::current_root(owner, vcpu, frame.rdi) as u64,
        SERVICE_MM_INVALIDATE => {
            frame.rax = crate::mm::invalidate(owner, vcpu, frame.rdi, frame.rsi, frame.rdx) as u64
        }
        SERVICE_SET_GSBASE => {
            // trap.S has swapped GS: update the inactive CPL3 base, never
            // this monitor's active per-CPU base. Authorization above must
            // precede the MSR write, including for canonical but hostile input.
            if frame.rdi >= context::USER_LIMIT {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                unsafe { crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, frame.rdi) };
                local.linux_gs_base.store(frame.rdi, Ordering::Release);
                frame.rax = 0;
            }
        }
        SERVICE_EXCEPTION_REGISTER => frame.rax = local.exceptions.register(frame.rdi) as u64,
        _ => frame.rax = GATE_INVALID_ARGUMENT as u64,
    }
    assert!(crate::pkru::restore_domain(original_pkru));
}
