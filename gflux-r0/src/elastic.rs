//! Worker-local dispatch across admitted resident contexts. Instance identity
//! comes from the selected context, never an array position or LC/BE number.
use crate::smp::InterruptFrame;
use core::arch::asm;
pub(crate) struct Resident {
    frame: Option<InterruptFrame>,
    fsbase: u64,
    gsbase: u64,
    pkru: u32,
    idle: bool,
    notify_state: u64,
}
impl Resident {
    pub(crate) const fn new() -> Self {
        Self {
            frame: None,
            fsbase: 0,
            gsbase: 0,
            pkru: 0,
            idle: false,
            notify_state: 0,
        }
    }
}
struct Stats {
    handoffs: u64,
    preemptions: u64,
    halts: u64,
    last_switch: u64,
}
crate::percpu::def_percpu! {static STATE:Stats=Stats{handoffs:0,preemptions:0,halts:0,last_switch:0};}
fn local(slot: usize) -> crate::percpu::LocalGuard<'static, Resident> {
    // SAFETY: the admitted resident is pinned to this R0 worker.
    unsafe { crate::residency::get(slot).saved.access() }
}
fn capture(frame: &InterruptFrame, pkru: u32, idle: bool) {
    let slot = crate::smp::current_slot();
    let mask = crate::cpu::xstate_mask();
    let xstate = crate::residency::get(slot).xstate;
    local(slot).with_mut(|r| {
        r.frame = Some(*frame);
        r.pkru = pkru;
        r.idle = idle;
        r.notify_state = crate::smp::local_state().notify().state();
        unsafe {
            asm!("rdfsbase {}", out(reg) r.fsbase, options(nomem, nostack, preserves_flags));
            r.gsbase = crate::smp::registered_guest_gs();
            asm!("xsave64 [{}]", in(reg) xstate, in("eax") mask as u32,
                 in("edx") (mask >> 32) as u32, options(nostack));
        }
    });
}
fn saved(slot: usize) -> bool {
    local(slot).with(|r| r.frame.is_some())
}
fn runnable(slot: usize) -> bool {
    local(slot).with(|r| r.frame.is_some() && !r.idle)
}
fn restore(slot: usize, frame: &mut InterruptFrame) -> u32 {
    let old = crate::smp::current_slot();
    crate::smp::select_slot(slot);
    STATE.access().with_mut(|s| {
        s.handoffs += u64::from(old != slot);
        s.last_switch = crate::perf::clock::rdtsc_begin();
    });
    if crate::smp::begin_linux(frame) {
        return 0;
    }
    let r = crate::residency::get(slot);
    let mask = crate::cpu::xstate_mask();
    assert_eq!(crate::mm::resume_resident(r.owner(), r.state.id() as u8), 0);
    local(slot).with_mut(|saved| {
        assert_eq!(
            r.state.notify().state(),
            saved.notify_state,
            "suspended IRQ mask changed: owner={}",
            r.owner()
        );
        *frame = saved.frame.take().expect("resident continuation missing");
        saved.idle = false;
        unsafe {
            asm!("wrfsbase {}", in(reg) saved.fsbase, options(nostack, preserves_flags));
            crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, saved.gsbase);
            asm!("xrstor64 [{}]", in(reg) r.xstate, in("eax") mask as u32,
                 in("edx") (mask >> 32) as u32, options(nostack));
        }
        saved.pkru
    })
}
fn next(current: usize) -> Option<usize> {
    let count = crate::residency::local_entries().len();
    (1..count)
        .map(|offset| (current + offset) % count)
        .find(|&slot| {
            crate::smp::has_boot_entry(slot)
                || runnable(slot)
                || (saved(slot) && crate::smp::endpoint_pending(slot))
        })
}
pub fn preempt_for_pending(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled() || frame.cs & 3 != 3 {
        return pkru;
    }
    let now = crate::perf::clock::rdtsc_begin();
    // Bound handoff rate while allowing a ready resident to make progress.
    if STATE
        .access()
        .with(|s| now.wrapping_sub(s.last_switch) < crate::cpu::tsc_hz() / 4000)
    {
        return pkru;
    }
    let current = crate::smp::current_slot();
    let Some(slot) = next(current) else {
        return pkru;
    };
    capture(frame, pkru, false);
    STATE.access().with_mut(|s| s.preemptions += 1);
    restore(slot, frame)
}
pub fn idle(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled() {
        while !crate::smp::local_pending() {
            STATE.access().with_mut(|s| s.halts += 1);
            unsafe {
                asm!("sti; hlt; cli", options(nostack));
            }
        }
        return pkru;
    }
    let current = crate::smp::current_slot();
    capture(frame, pkru, true);
    loop {
        if let Some(slot) = next(current) {
            return restore(slot, frame);
        }
        if crate::smp::endpoint_pending(current) && saved(current) {
            return restore(current, frame);
        }
        STATE.access().with_mut(|s| s.halts += 1);
        unsafe {
            asm!("sti; hlt; cli", options(nostack));
        }
    }
}
pub fn stats_snapshot() -> [u64; 5] {
    let local = crate::smp::syscall_state();
    STATE.access().with(|s| {
        [
            local.id() as u64,
            local.owner(),
            s.handoffs,
            s.preemptions,
            s.halts,
        ]
    })
}
pub fn stop(frame: &mut InterruptFrame) -> u32 {
    let current = crate::smp::current_slot();
    local(current).with_mut(|r| {
        r.frame = None;
        r.idle = true;
    });
    loop {
        let n = crate::residency::local_entries().len();
        for offset in 1..n {
            let slot = (current + offset) % n;
            if crate::smp::has_boot_entry(slot) || saved(slot) {
                return restore(slot, frame);
            }
        }
        unsafe {
            asm!("sti; hlt; cli", options(nostack));
        }
    }
}
