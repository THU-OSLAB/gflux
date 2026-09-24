use core::arch::asm;
use core::sync::atomic::{AtomicU64, Ordering};

use gflux_r0::core_alloc::{CoreAllocator, CoreLease};
use gflux_r0::mailbox::{CONTROL_WORKER_READY, ControlMailbox, ControlRequest};

use crate::MAX_CPUS;
use crate::irq;
use crate::lapic::LocalApic;

pub const TIMER_VECTOR: u8 = 0xf0;
const TIMER_SELF_TEST_COUNT: u32 = 1_000;
const TIMER_PERIODIC_COUNT: u32 = 10_000_000;
const TIMER_SELF_TEST_TIMEOUT_CYCLES: u64 = 50_000_000;
const TIMER_POLL_HZ: u64 = 500_000;
const CONSOLE_POLL_HZ: u64 = 1_000;
const PIC_MASTER_DATA_PORT: u16 = 0x21;
const PIC_SLAVE_DATA_PORT: u16 = 0xa1;
const PIC_MASK_ALL_IRQS: u8 = 0xff;

static TIMER_TICKS: AtomicU64 = AtomicU64::new(0);
static CORE_ALLOCATOR: CoreAllocator<MAX_CPUS> = CoreAllocator::new();
static CONTROL_MAILBOX: ControlMailbox<MAX_CPUS> = ControlMailbox::new();
static LINUX_TIMER_POLL_TICKS: AtomicU64 = AtomicU64::new(0);
static LINUX_CONSOLE_POLL_TICKS: AtomicU64 = AtomicU64::new(0);

const BRINGUP_GFLUX_ID: u32 = 1;

pub fn initialize() -> u64 {
    mask_legacy_pic();
    let before = TIMER_TICKS.load(Ordering::Acquire);
    let lapic = LocalApic::current();
    lapic.configure_one_shot_timer(TIMER_VECTOR, TIMER_SELF_TEST_COUNT);

    // Keep TCG from hanging indefinitely if its LAPIC timer model is absent or
    // too slow. KVM must observe the hardware-backed tick within this budget.
    let deadline = rdtsc().wrapping_add(TIMER_SELF_TEST_TIMEOUT_CYCLES);
    irq::enable();
    while TIMER_TICKS.load(Ordering::Acquire) == before && rdtsc() < deadline {
        core::hint::spin_loop();
    }
    irq::disable();
    let observed = TIMER_TICKS.load(Ordering::Acquire);
    lapic.configure_periodic_timer(TIMER_VECTOR, TIMER_PERIODIC_COUNT);
    observed
}

fn mask_legacy_pic() {
    // SeaBIOS leaves the 8259 PIC active. Once IF is set, its IRQ0 would use
    // vector 8 and collide with x86 #DF, so r0 masks both PICs before APIC mode.
    unsafe {
        asm!(
            "out dx, al",
            in("dx") PIC_MASTER_DATA_PORT,
            in("al") PIC_MASK_ALL_IRQS,
            options(nomem, nostack, preserves_flags)
        );
        asm!(
            "out dx, al",
            in("dx") PIC_SLAVE_DATA_PORT,
            in("al") PIC_MASK_ALL_IRQS,
            options(nomem, nostack, preserves_flags)
        );
    }
}

fn rdtsc() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "lfence",
            "rdtsc",
            out("eax") low,
            out("edx") high,
            options(nomem, nostack)
        );
    }
    (u64::from(high) << u32::BITS) | u64::from(low)
}

pub fn handle_timer_interrupt() {
    TIMER_TICKS.fetch_add(1, Ordering::Release);
    LocalApic::current().eoi();
}

pub fn initialize_core_pool(online: u64, sidecar: u8) -> CoreLease {
    CORE_ALLOCATOR
        .initialize(online, sidecar)
        .expect("invalid sidecar core topology");
    let workers = online.count_ones() as u8 - 1;
    if workers == 0 {
        return CoreLease {
            owner: BRINGUP_GFLUX_ID,
            cores: 0,
        };
    }
    CORE_ALLOCATOR
        .allocate(BRINGUP_GFLUX_ID, workers)
        .expect("failed to assign bring-up gflux workers")
}

pub fn submit_worker_ready(vcpu: u8, instance: u32) -> bool {
    CONTROL_MAILBOX
        .push(ControlRequest {
            opcode: CONTROL_WORKER_READY,
            instance,
            vcpu: u32::from(vcpu),
            reserved: 0,
        })
        .is_ok()
}

pub fn verify_worker_mailbox(worker_mask: u64) -> u64 {
    let mut ready = 0_u64;
    while let Ok(request) = CONTROL_MAILBOX.pop() {
        if request.opcode != CONTROL_WORKER_READY
            || request.instance != BRINGUP_GFLUX_ID
            || request.vcpu >= u64::BITS
        {
            panic!("invalid sidecar control request");
        }
        let bit = 1_u64 << request.vcpu;
        if worker_mask & bit == 0 || ready & bit != 0 {
            panic!("worker-ready request violates active lease");
        }
        ready |= bit;
    }
    assert_eq!(ready, worker_mask);
    ready
}

/// The BSP is the permanently pinned sidecar. It owns timer and future core
/// allocation work and never participates in a scheduler run queue.
pub fn run() -> ! {
    let poll_ticks = LINUX_TIMER_POLL_TICKS.load(Ordering::Acquire);
    if poll_ticks != 0 {
        // A dedicated sidecar polls timer deadlines at TIMER_POLL_HZ. Console I/O
        // retains its independent 1 ms cadence, rather than accelerating
        // when timer polling is tuned.
        let console_ticks = LINUX_CONSOLE_POLL_TICKS.load(Ordering::Acquire);
        assert!(console_ticks != 0);
        let mut next = rdtsc();
        let mut next_console = next;
        irq::enable();
        loop {
            let now = rdtsc();
            if now >= next {
                crate::smp::poll_linux_timers(now);
                next = now.saturating_add(poll_ticks);
            }
            if now >= next_console {
                crate::console::poll();
                // Input latency is bounded without interrupting a throttled
                // Linux TTY at the high-frequency timer polling rate.
                next_console = now.saturating_add(console_ticks);
            }
            core::hint::spin_loop();
        }
    }
    loop {
        irq::enable_and_halt();
    }
}

pub fn enable_linux_timers(tsc_hz: u64) {
    LINUX_CONSOLE_POLL_TICKS.store((tsc_hz / CONSOLE_POLL_HZ).max(1), Ordering::Release);
    LINUX_TIMER_POLL_TICKS.store((tsc_hz / TIMER_POLL_HZ).max(1), Ordering::Release);
}
