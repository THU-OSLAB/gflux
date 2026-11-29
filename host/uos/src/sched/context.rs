//! Complete suspended guest context. CPU-owned state never has a partial frame.
use crate::{entry::frame::InterruptFrame, sched};
use core::arch::asm;

pub(crate) struct CpuContext {
    frame: InterruptFrame,
    fsbase: u64,
    gsbase: u64,
    pkru: u32,
    notify_state: u64,
}

pub(crate) enum RunState {
    ReadyToBoot,
    Running,
    Suspended { context: CpuContext, runnable: bool },
    Stopped,
}

impl RunState {
    pub(crate) fn suspended(&self) -> bool {
        matches!(self, Self::Suspended { .. })
    }

    pub(crate) fn runnable(&self) -> bool {
        matches!(self, Self::Suspended { runnable: true, .. })
    }
}

pub(crate) fn capture(frame: &InterruptFrame, pkru: u32, runnable: bool) {
    let cpu = sched::current().expect("dispatch outside instance");
    let mask = crate::cpu::xstate_mask();
    let fsbase: u64;
    unsafe {
        asm!("rdfsbase {}", out(reg) fsbase, options(nomem, nostack, preserves_flags));
        asm!("xsave64 [{}]", in(reg) cpu.xstate(), in("eax") mask as u32, in("edx") (mask >> 32) as u32, options(nostack));
    }
    let context = CpuContext {
        frame: *frame,
        fsbase,
        gsbase: crate::entry::notify::registered_guest_gs(),
        pkru,
        notify_state: cpu.state.notify().state(),
    };
    cpu.context()
        .with_mut(|state| *state = RunState::Suspended { context, runnable });
}

pub(crate) fn restore(slot: usize, frame: &mut InterruptFrame) -> u32 {
    sched::select(slot);
    if crate::entry::notify::begin_linux(frame) {
        sched::get(slot)
            .context()
            .with_mut(|state| *state = RunState::Running);
        return 0;
    }
    let cpu = sched::get(slot);
    // No CPU-local borrow crosses MM locks, TLB waits or callbacks.
    assert_eq!(
        crate::mm::resume_resident(cpu.owner(), cpu.state.id() as u8),
        0
    );
    let context = cpu.context().with_mut(|state| {
        let RunState::Suspended { context, .. } = core::mem::replace(state, RunState::Running)
        else {
            panic!("invalid instance CPU restore transition");
        };
        context
    });
    assert_eq!(
        cpu.state.notify().state(),
        context.notify_state,
        "suspended IRQ mask changed: owner={}",
        cpu.owner()
    );
    *frame = context.frame;
    let mask = crate::cpu::xstate_mask();
    unsafe {
        asm!("wrfsbase {}", in(reg) context.fsbase, options(nostack, preserves_flags));
        crate::cpu::msr::write(crate::cpu::msr::IA32_KERNEL_GS_BASE, context.gsbase);
        asm!("xrstor64 [{}]", in(reg) cpu.xstate(), in("eax") mask as u32, in("edx") (mask >> 32) as u32, options(nostack));
    }
    context.pkru
}
