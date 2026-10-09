//! Resident LC/BE handoffs owned by the R0 CPU. No sidecar transaction,
//! global allocation lock, queue selection, or R3-CPU remapping.
use crate::smp::InterruptFrame;
use core::arch::asm;

const LC: usize = 0;
const BE: usize = 1;
struct Resident {
    frame: Option<InterruptFrame>,
    fsbase: u64,
    gsbase: u64,
    pkru: u32,
    idle: bool,
}
impl Resident {
    const fn new() -> Self {
        Self {
            frame: None,
            fsbase: 0,
            gsbase: 0,
            pkru: 0,
            idle: false,
        }
    }
}
struct CpuResidency {
    residents: [Resident; 2],
    handoffs: u64,
    preemptions: u64,
    halts: u64,
}
crate::percpu::def_percpu! {
    static STATE: CpuResidency = CpuResidency {
        residents: [const { Resident::new() }; 2],
        handoffs: 0, preemptions: 0, halts: 0,
    };
}

fn capture(frame: &InterruptFrame, pkru: u32, idle: bool) {
    let slot = crate::smp::current_slot();
    let mask = crate::cpu::xstate_mask();
    let xstate = crate::instance::xstate_buffer(crate::smp::local_state().id(), slot);
    STATE.access().with_mut(|state| {
        let resident = &mut state.residents[slot];
        resident.frame = Some(*frame);
        resident.pkru = pkru;
        resident.idle = idle;
        unsafe {
            asm!("rdfsbase {}", out(reg) resident.fsbase, options(nomem, nostack, preserves_flags));
            // GS belongs to the R3 kernel; an App selector load can clear the
            // hardware base. Preserve the registered base as ordinary IRQ
            // delivery does, rather than resuming a broken kernel GS.
            resident.gsbase = crate::smp::registered_guest_gs();
            // Full XSAVE: each resident has its own permanent aligned area.
            asm!("xsave64 [{}]", in(reg) xstate,
                in("eax") mask as u32, in("edx") (mask >> 32) as u32, options(nostack));
        }
    });
}
fn saved(slot: usize) -> bool {
    STATE
        .access()
        .with(|state| state.residents[slot].frame.is_some())
}
fn runnable(slot: usize) -> bool {
    STATE
        .access()
        .with(|state| state.residents[slot].frame.is_some() && !state.residents[slot].idle)
}
fn restore(slot: usize, frame: &mut InterruptFrame) -> u32 {
    let previous = crate::smp::current_slot();
    crate::smp::select_slot(slot);
    if crate::smp::begin_linux(frame) {
        STATE
            .access()
            .with_mut(|state| state.handoffs += u64::from(previous != slot));
        return 0;
    }
    let mask = crate::cpu::xstate_mask();
    let xstate = crate::instance::xstate_buffer(crate::smp::local_state().id(), slot);
    assert_eq!(
        crate::mm::resume_resident(slot as u64 + 1, crate::smp::local_state().id() as u8),
        0
    );
    STATE.access().with_mut(|state| {
        let resident = &mut state.residents[slot];
        *frame = resident.frame.take().expect("resident has no continuation");
        resident.idle = false;
        unsafe {
            asm!("wrfsbase {}", in(reg) resident.fsbase, options(nostack, preserves_flags));
            crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, resident.gsbase);
            asm!("xrstor64 [{}]", in(reg) xstate,
                in("eax") mask as u32, in("edx") (mask >> 32) as u32, options(nostack));
        }
        state.handoffs += u64::from(previous != slot);
        resident.pkru
    })
}

/// BE is interrupted directly, including in its R3 kernel/software IRQ-off
/// sections. CPL0 arrivals only publish wakeup state: an idle gate's own
/// CPL3 frame is the continuation, not its nested CPL0 interrupt frame.
pub fn preempt_for_pending(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled()
        || frame.cs & 3 != 3
        || crate::smp::current_slot() != BE
        || !crate::smp::endpoint_pending(LC)
        || !saved(LC)
    {
        return pkru;
    }
    capture(frame, pkru, false);
    STATE.access().with_mut(|state| state.preemptions += 1);
    restore(LC, frame)
}

/// R3's idle task calls with software IRQs masked. No guard or MM lock spans
/// HLT. The STI shadow closes the local pending-check/sleep race. Wakeups
/// posted to a resident while it is suspended retain their instance identity.
pub fn idle(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled() {
        while !crate::smp::local_pending() {
            STATE.access().with_mut(|state| state.halts += 1);
            unsafe { asm!("sti; hlt; cli", options(nostack)) };
        }
        return pkru;
    }
    let current = crate::smp::current_slot();
    capture(frame, pkru, true);
    loop {
        if crate::smp::endpoint_pending(LC) && saved(LC) {
            return restore(LC, frame);
        }
        if crate::smp::has_boot_entry(BE)
            || runnable(BE)
            || (crate::smp::endpoint_pending(BE) && saved(BE))
        {
            return restore(BE, frame);
        }
        // An instance that is idling has no runnable task; any packet, timer
        // or IPI can make it runnable again. With neither endpoint ready,
        // wait locally rather than using a central allocator or a spin loop.
        STATE.access().with_mut(|state| state.halts += 1);
        unsafe { asm!("sti; hlt; cli", options(nostack)) };
        if crate::smp::endpoint_pending(current) && saved(current) {
            return restore(current, frame);
        }
    }
}

pub fn stats_snapshot() -> [u64; 5] {
    let local = crate::smp::syscall_state();
    STATE.access().with(|state| {
        [
            local.id() as u64,
            local.owner(),
            state.handoffs,
            state.preemptions,
            state.halts,
        ]
    })
}

/// Stop only the current resident, retaining the R0 CPU for its partner.
pub fn stop(frame: &mut InterruptFrame) -> u32 {
    let current = crate::smp::current_slot();
    STATE.access().with_mut(|state| {
        state.residents[current].frame = None;
        state.residents[current].idle = true;
    });
    let partner = 1 - current;
    loop {
        if crate::smp::has_boot_entry(partner) || saved(partner) {
            return restore(partner, frame);
        }
        unsafe { asm!("sti; hlt; cli", options(nostack)) };
    }
}
