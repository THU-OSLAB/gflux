//! Guest-CPU boot handoff and host operations on the current VM CPU.
use core::arch::asm;

use gflux_abi::uos::abi::GATE_INVALID_ARGUMENT;

use super::NOTIFY_VECTOR;
use super::frame::InterruptFrame;
use crate::MAX_CPUS;
use crate::cpu::deadline::DeadlineTimer;
use crate::cpu::lapic::LocalApic;
use crate::cpu::smp::{endpoint, local_state, online_mask, owner_of, retire_stopped_cpu};
use crate::instance::cpu::{BootContext, Endpoint};

/// Decide whether to enter the parked ring-3 context or acknowledge a kick.
pub fn handle_notify_interrupt(frame: &mut InterruptFrame) {
    let lapic = LocalApic::current();
    if begin_linux(frame) {
        lapic.eoi();
        return;
    }
    // A poster wakes a halted CPU or makes a running application stop at the
    // switcher; the pending bit is already in the state page.
    lapic.eoi();
}

/// Start a resident kernel once. Incoming host execution is on supervisor
/// mappings shared by both roots; the private boot frame is entered by IRET.
pub(crate) fn begin_linux(frame: &mut InterruptFrame) -> bool {
    let local = local_state();
    let Some(boot) = local.take_boot() else {
        return false;
    };
    let entry = boot.entry;
    crate::cpu::enable();
    local.set_active(true);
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
        unsafe { crate::cpu::smp::user_stack_top(local.id() as u8) }
    };
    *frame = InterruptFrame::boot(entry, stack, boot.info);
    crate::println!(
        "[gflux-uos] Linux CPU handoff: host_cpu={} instance={} entry={:#x}",
        local.id(),
        syscall_state().owner(),
        entry
    );
    true
}

pub fn start_linux(owner: u64, entry: u64, info: u64, cpu_mask: u64) {
    assert!(cpu_mask != 0);
    // The BSP starts an explicit instance before it has a current guest context.
    // Entry validation must use that instance's root for both input formats.
    let root = crate::instance::root_for(owner).expect("instance not published");
    let (flags, _) =
        crate::mm::translation::translate_root(root, entry).expect("instance entry unmapped");
    assert_eq!(flags & crate::mm::paging::NO_EXECUTE, 0);
    for (logical, host_cpu) in (0..MAX_CPUS)
        .filter(|host_cpu| cpu_mask & (1 << host_cpu) != 0)
        .enumerate()
    {
        let remote = endpoint(host_cpu, owner);
        remote.prepare_boot(BootContext {
            entry,
            info: info + (logical * size_of::<gflux_abi::uos::boot::BootInfo>()) as u64,
        });
        if owner_of(host_cpu) == owner {
            LocalApic::current().send_ipi(host_cpu as u8, NOTIFY_VECTOR);
        }
    }
}

/// Borrowed access to published host_cpu metadata, with no duplicate state.
pub(crate) struct SyscallState(&'static Endpoint);

impl SyscallState {
    pub(crate) fn id(&self) -> usize {
        self.0.id()
    }

    pub(crate) fn owner(&self) -> u64 {
        self.0.owner()
    }

    pub(crate) fn register_timer(&self, address: u64) -> i64 {
        if !address.is_multiple_of(align_of::<DeadlineTimer>() as u64)
            || !crate::mm::translation::user_range(
                address,
                size_of::<DeadlineTimer>() as u64,
                true,
                false,
            )
        {
            return GATE_INVALID_ARGUMENT;
        }
        // The guest registers permanent per-CPU kernel storage. Rebinding may
        // repeat the same address, but must never retire storage under it.
        let pointer = crate::mm::translation::permanent_pointer(address)
            .expect("timer backing missing") as *mut DeadlineTimer;
        match self.0.register_timer(pointer) {
            Ok(()) => {
                crate::cpu::timer::start_local();
                0
            }
            Err(old) if old == pointer => 0,
            Err(_) => GATE_INVALID_ARGUMENT,
        }
    }
}

pub(crate) fn syscall_state() -> SyscallState {
    SyscallState(local_state())
}

/// Permanently halt the calling guest CPU; the instance assignment and memory
/// stay reserved.
pub(crate) fn stop_current_cpu(code: u64) -> ! {
    stop_cpu(local_state(), code)
}

pub(crate) fn stop_cpu(local: &Endpoint, code: u64) -> ! {
    local.set_active(false);
    local.disarm_timer(crate::cpu::tsc());
    assert_eq!(
        crate::mm::syscall::switch(local.owner(), local.id() as u8, 0),
        0
    );
    retire_stopped_cpu();
    crate::println!(
        "[gflux-uos] Linux CPU stopped: host_cpu={} code={} online={:#x}",
        local.id(),
        code,
        online_mask()
    );
    crate::halt();
}

pub(crate) fn notification_target(logical: u64) -> Option<u8> {
    if logical >= MAX_CPUS as u64 {
        return None;
    }
    let target = local_state().target(logical as usize);
    (usize::from(target) < MAX_CPUS).then_some(target)
}
