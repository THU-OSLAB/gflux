//! Notification entry, R3 CPU handoff and context return dispatch.
use crate::MAX_CPUS;
use crate::abi::context::{self};
use crate::abi::{
    GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS, NOTIFY_VECTOR, SyntheticUintrFrame,
};
use crate::boot::tests::{self, USER_CONTROLS};
use crate::cpu::deadline::DeadlineTimer;
use crate::cpu::lapic::LocalApic;
use crate::cpu::smp::{
    count_path, endpoint, local_registration, local_state, online_mask, owner_of, path_snapshot,
    registered_handlers, remote_state, retire_stopped_cpu, return_slot_active, user_stack_top,
};
use crate::entry::frame::InterruptFrame;
use crate::instance::cpu::{BootContext, Endpoint};
use crate::instance::registration::RegisteredHandlers;
#[cfg(any(feature = "ipi-bench", feature = "ipi-path-probe"))]
use crate::perf::clock::rdtsc_begin;
use core::arch::asm;
use core::sync::atomic::Ordering;
pub fn handle_notify_interrupt(frame: *mut InterruptFrame) {
    #[cfg(feature = "ipi-bench")]
    let direct_entry_tsc = rdtsc_begin();
    #[cfg(feature = "ipi-path-probe")]
    let entry_tsc = rdtsc_begin();
    let lapic = LocalApic::current();
    #[cfg(any(feature = "ipi-bench", feature = "ipi-path-probe"))]
    let local = local_state();
    count_path(crate::abi::PathCounter::NotifyIpis);
    let frame = unsafe { &mut *frame };
    let interrupted_pkru =
        crate::cpu::pkru::enter_r0_domain().expect("invalid PKRU at notification entry");
    #[cfg(feature = "ipi-bench")]
    crate::perf::ipi::mark_r0_entry(local.id(), direct_entry_tsc);
    if crate::instance::shared_image() && syscall_state().owner() == 0 {
        lapic.eoi();
        retire_stopped_cpu();
        crate::halt();
    }
    if begin_linux(frame) {
        lapic.eoi();
        return;
    }
    let interrupted_pkru = crate::sched::preempt_for_pending(frame, interrupted_pkru);
    #[cfg(feature = "ipi-path-probe")]
    let before_dispatch = rdtsc_begin();
    let entered_handler = dispatch_pending(local_state(), frame, interrupted_pkru);
    #[cfg(feature = "ipi-path-probe")]
    let after_dispatch = rdtsc_begin();
    if !entered_handler {
        assert!(crate::cpu::pkru::restore_domain(interrupted_pkru));
    }
    // A return-gate continuation has no hardware interrupt to acknowledge.
    // Only the actual LAPIC entry issues EOI, once, after draining r0 work.
    lapic.eoi();
    #[cfg(feature = "ipi-path-probe")]
    crate::perf::ipi_path::record(
        local.id(),
        entered_handler,
        entry_tsc,
        before_dispatch,
        after_dispatch,
        crate::perf::clock::rdtsc_end(),
    );
}

#[cfg(feature = "ipi-bench")]
pub fn mark_ipi_bench_r0_exit() {
    let local = local_state();
    crate::perf::ipi::mark_r0_exit(local.id(), crate::perf::clock::rdtsc_end());
}

pub(crate) fn has_boot_entry(slot: usize) -> bool {
    crate::sched::get(slot).state.boot_pending()
}

/// Start a resident kernel once. Incoming R0 execution is on supervisor
/// mappings shared by both roots; the private boot frame is entered by IRET.
pub(crate) fn begin_linux(frame: &mut InterruptFrame) -> bool {
    let local = local_state();
    let Some(boot) = local.take_boot() else {
        return false;
    };
    let entry = boot.entry;
    assert!(!return_slot_active());
    crate::cpu::enable();
    local.notify().disable();
    local.set_ready(false);
    local.set_active(true);
    local_registration().with_mut(|state| {
        state.exceptions = None;
        state.handlers = None;
    });
    if crate::instance::shared_image() {
        unsafe {
            crate::mm::tlb::activate_root(
                syscall_state().owner(),
                0,
                crate::instance::kernel_root(),
                0,
            );
        }
    }
    unsafe {
        asm!("wrfsbase {}", in(reg) 0_u64, options(nostack, preserves_flags));
        crate::cpu::msr::write(crate::cpu::msr::IA32_KERNEL_GS_BASE, 0);
    }
    let stack = if crate::instance::shared_image() {
        crate::instance::boot_stack(local.id())
    } else {
        unsafe { user_stack_top(local.id() as u8) }
    };
    *frame = InterruptFrame::boot(entry, stack, boot.info);
    crate::println!(
        "[gflux-monitor] Linux CPU handoff: r0cpu={} instance={} entry={:#x}",
        local.id(),
        syscall_state().owner(),
        entry
    );
    true
}

pub fn start_linux(owner: u64, entry: u64, info: u64, cpu_mask: u64) {
    crate::boot::profile::instance(owner, "start.request");
    assert!(cpu_mask != 0);
    // The BSP starts an explicit instance before it has a current R3 context.
    // Entry validation must use that instance's root for both input formats.
    let root = crate::instance::root_for(owner).expect("instance not published");
    let (flags, _) =
        crate::mm::image::translate_root(root, entry).expect("instance entry unmapped");
    assert_eq!(flags & crate::mm::paging::NO_EXECUTE, 0);
    for (logical, r0cpu) in (0..MAX_CPUS)
        .filter(|r0cpu| cpu_mask & (1 << r0cpu) != 0)
        .enumerate()
    {
        let remote = endpoint(r0cpu, owner);
        remote.prepare_boot(BootContext {
            entry,
            info: info + (logical * size_of::<crate::abi::LinuxBootInfo>()) as u64,
        });
        if owner_of(r0cpu) == owner {
            LocalApic::current().send_ipi(r0cpu as u8, NOTIFY_VECTOR);
        }
    }
}

/// Borrowed access to published r0cpu metadata, with no duplicate state.
pub(crate) struct SyscallState(&'static Endpoint);

impl SyscallState {
    pub(crate) fn id(&self) -> usize {
        self.0.id()
    }

    pub(crate) fn owner(&self) -> u64 {
        self.0.owner()
    }

    pub(crate) fn is_linux(&self) -> bool {
        self.0.active()
    }

    pub(crate) fn register_timer(&self, address: u64) -> i64 {
        if !address.is_multiple_of(align_of::<DeadlineTimer>() as u64)
            || !crate::mm::image::user_range(
                address,
                size_of::<DeadlineTimer>() as u64,
                true,
                false,
            )
        {
            return GATE_INVALID_ARGUMENT;
        }
        // R3 registers permanent per-CPU kernel storage. Rebinding may repeat
        // the same address, but must never retire storage under the sidecar.
        let pointer = crate::mm::image::permanent_pointer(address).expect("timer backing missing")
            as *mut DeadlineTimer;
        match self.0.register_timer(pointer) {
            Ok(_) => {
                crate::cpu::timer::start_local();
                0
            }
            Err(old) if old == pointer => 0,
            Err(_) => GATE_INVALID_ARGUMENT,
        }
    }

    pub(crate) fn count(&self, counter: crate::abi::PathCounter) {
        count_path(counter);
    }

    pub(crate) fn path_snapshot(&self) -> [u64; crate::abi::PathCounter::COUNT] {
        path_snapshot()
    }
}

pub(crate) fn syscall_state() -> SyscallState {
    SyscallState(local_state())
}

/// Permanently halt the calling R3 CPU; the instance assignment and memory stay reserved.
pub(crate) fn stop_current_cpu(code: u64) -> ! {
    stop_cpu(local_state(), code)
}

pub(crate) fn set_linux_gs_base(base: u64) {
    local_registration().with_mut(|state| state.gs_base = base);
}

pub(crate) fn registered_guest_gs() -> u64 {
    local_registration().with(|state| state.gs_base)
}

/// A suspended endpoint can accumulate timer/IPI/device work without another
/// edge after it resumes. Drain its existing pending state before returning;
/// its original software IRQ mask still controls R3 handler entry.
pub(crate) fn resume_resident_pending(frame: &mut InterruptFrame, pkru: u32) {
    if !dispatch_pending(local_state(), frame, pkru) {
        assert!(crate::cpu::pkru::restore_domain(pkru));
    }
}

pub(crate) fn install_exceptions(config: context::ExceptionRegistration) {
    local_registration().with_mut(|state| state.exceptions = Some(config));
}

pub(crate) fn stop_resident(code: u64) {
    let local = local_state();
    local.set_ready(false);
    local.notify().disable();
    local.set_active(false);
    local.disarm_timer(crate::cpu::tsc());
    assert_eq!(
        crate::mm::switch(syscall_state().owner(), local.id() as u8, 0),
        0
    );
    crate::println!(
        "[gflux-monitor] resident stopped: r0cpu={} instance={} code={}",
        local.id(),
        syscall_state().owner(),
        code
    );
}

pub(crate) fn stop_cpu(local: &Endpoint, code: u64) -> ! {
    local.set_active(false);
    local.disarm_timer(crate::cpu::tsc());
    assert_eq!(crate::mm::switch(local.owner(), local.id() as u8, 0), 0);
    retire_stopped_cpu();
    crate::println!(
        "[gflux-monitor] Linux CPU stopped: r0cpu={} code={} online={:#x}",
        local.id(),
        code,
        online_mask()
    );
    crate::halt();
}

pub fn post_endpoint_notification(owner: u64, cpu: u8, vector: u8) -> bool {
    if cpu as usize >= MAX_CPUS || owner == 0 {
        return false;
    }
    let remote = if crate::instance::shared_image() {
        let Some(resident) = crate::instance::cpu(owner, cpu as usize) else {
            return false;
        };
        &resident.state
    } else {
        remote_state(cpu as usize)
    };
    if !remote.active() {
        return false;
    }
    send_soft_notification_to(&LocalApic::current(), cpu, remote, vector)
}

/// Hardware has already interrupted this queue's worker. Publish and deliver
/// through this entry frame, preserving software-masked pending notifications.
/// Neither the sidecar nor a self-IPI participates in this path.
pub fn handle_local_device_notification(frame: &mut InterruptFrame, owner: u64, vector: u8) {
    let local = endpoint(local_state().id(), owner);
    if !local.active() {
        return;
    }
    let pkru = crate::cpu::pkru::enter_r0_domain().expect("invalid PKRU at device IRQ entry");
    assert!(local.notify().notify(1_u64 << vector));
    let pkru = crate::sched::preempt_for_pending(frame, pkru);
    if syscall_state().owner() != owner || !dispatch_pending(local_state(), frame, pkru) {
        assert!(crate::cpu::pkru::restore_domain(pkru));
    }
}

pub(crate) fn endpoint_pending(slot: usize) -> bool {
    let endpoint = &crate::sched::get(slot).state;
    endpoint.pending()
}

pub fn local_pending() -> bool {
    local_state().notify().pending() != 0
}

/// Complete an explicit R3 context return while still on the R0 stack.
pub fn resume_notifications(frame: &mut InterruptFrame, pkru: u32, enabled: bool) {
    let local = local_state();
    if enabled {
        let _ = local.notify().enable();
    } else {
        local.notify().disable();
    }
    if !dispatch_pending(local, frame, pkru) {
        assert!(crate::cpu::pkru::restore_domain(pkru));
    }
}

/// Synchronous check after r3 enables notifications and observes pending work.
/// It uses the CPU's registered state, never a caller-supplied state pointer,
/// and does not acknowledge the LAPIC because the poll is synchronous.
/// Delivery core: the caller owns authorization, PKRU and the return transport.
/// A true result transfers the saved frame to the handler; it must use IRET.
pub(crate) fn poll_notifications(frame: &mut InterruptFrame, pkru: u32) -> bool {
    count_path(crate::abi::PathCounter::NotifyPolls);
    if registered_handlers().is_none() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return false;
    }
    // A bootstrap handler cannot recursively overwrite its protected slot.
    if return_slot_active() {
        return false;
    }
    dispatch_pending(local_state(), frame, pkru)
}

/// ReturnPoll is authorized by a successfully assisted committed return record,
/// which may describe App PKRU and must preserve all its restored GPRs.
pub(crate) fn poll_return_notifications(frame: &mut InterruptFrame) {
    let pkru = crate::cpu::pkru::enter_r0_domain().expect("invalid assisted return PKRU");
    if !poll_notifications(frame, pkru) {
        assert!(crate::cpu::pkru::restore_domain(pkru));
    }
}

/// Called after the common syscall entry has authorized the caller.
/// The r0cpu assignment, registration and pending state own notification delivery.
pub(crate) fn send_notification(target_logical: u64, vector: u64) -> i64 {
    if target_logical >= MAX_CPUS as u64 || vector >= u64::BITS as u64 {
        return GATE_INVALID_ARGUMENT;
    }
    let local = local_state();
    let target = local.target(target_logical as usize);
    if usize::from(target) >= MAX_CPUS || !local.ready() {
        return GATE_PERMISSION_DENIED;
    }
    let remote = endpoint(usize::from(target), syscall_state().owner());
    if !remote.ready() {
        return GATE_PERMISSION_DENIED;
    }
    send_soft_notification_to(&LocalApic::current(), target, remote, vector as u8);
    GATE_SUCCESS
}

pub(crate) fn notification_target(logical: u64) -> Option<u8> {
    if logical >= MAX_CPUS as u64 {
        return None;
    }
    let target = local_state().target(logical as usize);
    ((target as usize) < MAX_CPUS).then_some(target)
}

pub(crate) fn restore_linux_gs() {
    // Entry has SWAPGS'd to R0. Repair the inactive CPL3 base before R3
    // uses GS, including after an application's segment-selector write.
    let registered = local_registration().with(|state| state.gs_base);
    unsafe {
        if crate::cpu::msr::read(crate::cpu::msr::IA32_KERNEL_GS_BASE) != registered {
            crate::cpu::msr::write(crate::cpu::msr::IA32_KERNEL_GS_BASE, registered);
        }
    };
}

/// Called with guest interrupts masked and the kernel PKRU domain active.
/// Returns true when the frame now enters a CPL3 notification handler.
///
/// A completion can expose more pending bits without a producer sending an
/// IPI. Drain r0 work here and construct at most one user entry; subsequent
/// Linux re-enables via the shared protocol after detaching the entry frame.
fn dispatch_pending(local: &Endpoint, frame: &mut InterruptFrame, interrupted_pkru: u32) -> bool {
    let id = local.id();
    assert!(id < MAX_CPUS);
    let linux = local.active();
    // A Linux gate with IF clear must retain pending work for its CPL3 return.
    if linux && frame.cs & 3 != 3 {
        return false;
    }
    // The bootstrap probes retain their protected return-slot protocol.
    if return_slot_active() {
        return false;
    }
    while let Some(vector) = local.notify().try_claim() {
        if frame.cs & 3 == 3
            && (linux
                || local_registration()
                    .with_mut(|state| state.user_return.save(frame, interrupted_pkru)))
        {
            #[cfg(feature = "ipi-path-probe")]
            crate::perf::ipi_path::mark_vector(vector);
            let Some(RegisteredHandlers {
                notify_handler,
                handler_stack,
                ..
            }) = registered_handlers()
            else {
                crate::println!("[gflux-monitor] cpu{} has no notification handler", id);
                crate::halt();
            };
            let tail = SyntheticUintrFrame {
                uirrv: u64::from(vector),
                rip: frame.rip,
                rflags: frame.rflags,
                rsp: frame.rsp,
            };
            let tail_address = if linux {
                let address =
                    handler_stack - size_of::<crate::abi::LinuxNotificationFrame>() as u64;
                let extended = crate::abi::LinuxNotificationFrame {
                    frame: tail,
                    pkru: u64::from(interrupted_pkru),
                    reserved: 0,
                };
                let bytes = unsafe {
                    core::slice::from_raw_parts(
                        core::ptr::addr_of!(extended).cast(),
                        size_of_val(&extended),
                    )
                };
                // Permanent registered IRQ stack, owned by this stopped CPU.
                if !unsafe { crate::mm::image::copy_to_kernel_buffer(address, bytes) } {
                    stop_cpu(local, 1);
                }
                // No saved r0 frame survives the transfer. ENABLED stays
                // clear until Linux has copied GPR/FP state to its task stack.
                // Re-enabling can then admit nesting or schedule another task.
                local.notify().complete(false);
                count_path(crate::abi::PathCounter::Notifications);
                restore_linux_gs();
                address
            } else {
                // The freestanding probe can be interrupted inside a C helper
                // that uses RBX for its own locals. Pass its control pointer
                // explicitly after the four-word synthetic return frame.
                let address = handler_stack - size_of::<SyntheticUintrFrame>() as u64 - 8;
                unsafe { core::ptr::write_volatile(address as *mut SyntheticUintrFrame, tail) };
                unsafe {
                    core::ptr::write_volatile(
                        (address + size_of::<SyntheticUintrFrame>() as u64) as *mut u64,
                        core::ptr::addr_of!(USER_CONTROLS[id]) as u64,
                    )
                };
                address
            };
            frame.rip = notify_handler;
            frame.rsp = tail_address;
            // The interrupted flags belong to the UINTR tail, not to the
            // handler's execution. In particular TF must not single-step
            // its first instruction, and C entry requires DF clear.
            frame.rflags = context::RFLAGS_FIXED | context::RFLAGS_IF;
            return true;
        } else {
            tests::local().ipi_count.fetch_add(1, Ordering::Release);
            if !local.notify().complete(true) {
                return false;
            }
        }
    }
    false
}

/// Every valid post sends an IPI. Software masking only defers R3 handling,
/// never hardware notification; the receiver's local enable drains pending.
pub(crate) fn send_soft_notification(lapic: &LocalApic, target: u8, vector: u8) -> bool {
    let target_index = usize::from(target);
    if target_index >= MAX_CPUS {
        return false;
    }
    send_soft_notification_to(lapic, target, remote_state(target_index), vector)
}

#[inline(always)]
fn send_soft_notification_to(lapic: &LocalApic, target: u8, remote: &Endpoint, vector: u8) -> bool {
    let Some(mask) = 1_u64.checked_shl(u32::from(vector)) else {
        return false;
    };
    if !remote.notify().notify(mask) {
        return false;
    }
    lapic.send_ipi(target, NOTIFY_VECTOR);
    true
}

pub fn handle_fast_return(frame: *mut InterruptFrame) {
    let local = local_state();
    count_path(crate::abi::PathCounter::NotifyReturns);
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let interrupted_pkru = if id < MAX_CPUS && frame.cs & 3 == 3 {
        local_registration().with_mut(|state| state.user_return.restore(frame))
    } else {
        None
    };
    let Some(interrupted_pkru) = interrupted_pkru else {
        crate::println!(
            "[gflux-monitor] invalid ring3 interrupt return on cpu{}",
            id
        );
        crate::halt();
    };
    // Restore the protected interrupted frame before chaining another entry.
    // The new slot must save the original context and its PKRU, not the return
    // gate RIP/stack or the handler's permissive PKRU.
    let pending = local.notify().complete(true);
    let entered_handler = if pending {
        crate::cpu::pkru::enter_r0_domain().expect("invalid PKRU at notification return");
        dispatch_pending(local, frame, interrupted_pkru)
    } else {
        false
    };
    if !entered_handler && !crate::cpu::pkru::restore_domain(interrupted_pkru) {
        crate::println!(
            "[gflux-monitor] rejected notification return PKRU on cpu{}",
            id
        );
        crate::halt();
    }
    tests::local().ipi_count.fetch_add(1, Ordering::Release);
}
