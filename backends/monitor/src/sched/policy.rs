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

pub fn preempt_for_pending(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled() || frame.cs & 3 != 3 {
        return pkru;
    }
    let now = crate::perf::clock::rdtsc_begin();
    // Bound handoff rate while allowing a ready resident to make progress.
    if super::stats()
        .with(|s| now.wrapping_sub(s.last_switch) < crate::cpu::tsc_hz() / SWITCHES_PER_SECOND)
    {
        return pkru;
    }
    let current = crate::cpu::smp::current_slot();
    let Some(slot) = next(current) else {
        return pkru;
    };
    context::capture(frame, pkru, true);
    super::stats().with_mut(|s| s.preemptions += 1);
    restore(slot, frame)
}

pub fn idle(frame: &mut InterruptFrame, pkru: u32) -> u32 {
    if !crate::instance::elastic_enabled() {
        while !crate::entry::notify::local_pending() {
            super::stats().with_mut(|s| s.halts += 1);
            unsafe {
                asm!("sti; hlt; cli", options(nostack));
            }
        }
        return pkru;
    }
    let current = crate::cpu::smp::current_slot();
    context::capture(frame, pkru, false);
    loop {
        if let Some(slot) = next(current) {
            return restore(slot, frame);
        }
        if crate::entry::notify::endpoint_pending(current) && saved(current) {
            return restore(current, frame);
        }
        super::stats().with_mut(|s| s.halts += 1);
        unsafe {
            asm!("sti; hlt; cli", options(nostack));
        }
    }
}

pub fn stats_snapshot() -> [u64; 5] {
    let local = crate::entry::notify::syscall_state();
    super::stats().with(|s| {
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
    let current = crate::cpu::smp::current_slot();
    super::get(current)
        .context()
        .with_mut(|state| *state = context::RunState::Stopped);
    loop {
        let n = super::local_entries().len();
        for offset in 1..n {
            let slot = (current + offset) % n;
            if crate::entry::notify::has_boot_entry(slot) || saved(slot) {
                return restore(slot, frame);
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

fn restore(slot: usize, frame: &mut InterruptFrame) -> u32 {
    let old = super::slot();
    super::stats().with_mut(|s| {
        s.handoffs += u64::from(old != slot);
        s.last_switch = crate::perf::clock::rdtsc_begin();
    });
    context::restore(slot, frame)
}
