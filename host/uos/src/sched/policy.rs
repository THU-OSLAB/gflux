//! Round-robin policy. One slice is 250 us; boot and pending endpoints remain eligible.
use crate::entry::frame::InterruptFrame;
use crate::sched::context;
use core::arch::asm;
const SWITCHES_PER_SECOND: u64 = 4000;
fn next(current: usize) -> Option<usize> {
    let count = super::local_entries().len();
    (1..count)
        .map(|offset| (current + offset) % count)
        .find(|&slot| {
            crate::entry::notify::has_boot_entry(slot)
                || runnable(slot)
                || (saved(slot) && crate::entry::notify::endpoint_pending(slot))
        })
}

pub fn preempt_for_pending(frame: &mut InterruptFrame) {
    if !crate::instance::elastic_enabled() || frame.cs & 3 != 3 {
        return;
    }
    let now = crate::cpu::tsc::rdtsc_begin();
    // Bound handoff rate while allowing a ready resident to make progress.
    if super::stats()
        .with(|s| now.wrapping_sub(s.last_switch) < crate::cpu::tsc_hz() / SWITCHES_PER_SECOND)
    {
        return;
    }
    let current = crate::cpu::smp::current_slot();
    let Some(slot) = next(current) else {
        return;
    };
    context::capture(frame, true);
    super::stats().with_mut(|s| s.preemptions += 1);
    restore(slot, frame)
}

pub fn idle(frame: &mut InterruptFrame) {
    if !crate::instance::elastic_enabled() {
        while !crate::entry::notify::local_pending() {
            super::stats().with_mut(|s| s.halts += 1);
            unsafe {
                asm!("sti; hlt; cli", options(nostack));
            }
        }
        return;
    }
    let current = crate::cpu::smp::current_slot();
    context::capture(frame, false);
    loop {
        if let Some(slot) = next(current) {
            restore(slot, frame);
            return;
        }
        if crate::entry::notify::endpoint_pending(current) && saved(current) {
            restore(current, frame);
            return;
        }
        super::stats().with_mut(|s| s.halts += 1);
        unsafe {
            asm!("sti; hlt; cli", options(nostack));
        }
    }
}

pub fn stop(frame: &mut InterruptFrame) {
    let current = crate::cpu::smp::current_slot();
    super::get(current)
        .context()
        .with_mut(|state| *state = context::RunState::Stopped);
    loop {
        let n = super::local_entries().len();
        for offset in 1..n {
            let slot = (current + offset) % n;
            if crate::entry::notify::has_boot_entry(slot) || saved(slot) {
                restore(slot, frame);
                return;
            }
        }
        unsafe {
            asm!("sti; hlt; cli", options(nostack));
        }
    }
}

fn saved(slot: usize) -> bool {
    super::get(slot)
        .context()
        .with(context::RunState::suspended)
}

fn runnable(slot: usize) -> bool {
    super::get(slot).context().with(context::RunState::runnable)
}

fn restore(slot: usize, frame: &mut InterruptFrame) {
    let old = super::slot();
    super::stats().with_mut(|s| {
        s.handoffs += u64::from(old != slot);
        s.last_switch = crate::cpu::tsc::rdtsc_begin();
    });
    context::restore(slot, frame);
}
