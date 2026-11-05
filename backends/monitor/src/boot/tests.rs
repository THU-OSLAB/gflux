//! Bootstrap correctness checks and freestanding CPL3 fixtures.
//!
//! The bootstrap payload is also the initial parked context before Linux handoff;
//! it cannot simply be compiled out independently of that boot protocol.

use crate::entry::notify::send_soft_notification;

use crate::cpu::notify::SoftUintr;
#[cfg(not(test))]
use core::arch::global_asm;

use crate::MAX_CPUS;
use crate::abi::NOTIFY_TIMER;
use crate::cpu::lapic::LocalApic;
use crate::cpu::smp::{local_state, logical_cpu_count, online_mask, remote_state};
use crate::mm::address_space::AddressSpaceTable;
use crate::mm::shootdown::{
    COORDINATOR as TLB_COORDINATOR, poll_tlb_request, request_tlb_flush, synchronize_mappings,
    synchronize_tlb, tlb_mailbox,
};
use crate::mm::tlb::{
    TlbCapabilities, capabilities, current_root, enable_pcid, invalidate_pcid, load_cr3,
};
use crate::perf::clock::rdtsc_end;
use crate::sync::{CacheAligned, OnceValue};
use core::ptr::copy_nonoverlapping;
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

const AP_START_TIMEOUT: usize = 100_000_000;
const PAGE_SIZE: usize = 4096;
pub(crate) const FAULTS_PER_CPU: u64 = 32;

#[cfg(not(test))]
global_asm!(include_str!("../../../../tests/monitor/bootstrap/user.S"),
    cpu_register = const crate::abi::Syscall::CpuRegister as u64,
    ipi_bench = const cfg!(feature = "ipi-bench") as u8,
    options(att_syntax));
#[cfg(not(test))]
global_asm!(
    include_str!("../../../../tests/monitor/bootstrap/notification.S"),
    options(att_syntax)
);

pub(crate) fn run_early() {
    let notify = SoftUintr::new();
    let posted = notify.notify(1 << 5);
    let requested = notify.enable();
    let claimed = notify.try_claim();
    let pending = notify.complete(false);
    assert!(posted && requested && claimed == Some(5) && !pending);
    crate::println!("[gflux-monitor] software-UINTR state machine ready");
    let caps = check_address_spaces();
    crate::println!(
        "[gflux-monitor] address-space switch passed: pcid={} invpcid={}",
        caps.pcid,
        caps.invpcid
    );
}

/// Preserve the bootstrap handshake order: CPUs must finish IRQ masking
/// checks before the direct benchmark, and cannot enter Linux during tests.
pub(crate) fn run_cpus(online: u8, bsp: u8, cpu_mask: u64) {
    check_local_tlb_fence();
    check_tlb_shootdown(online, bsp);
    check_page_faults(online, bsp);
    check_irq_enable(online, bsp);
    check_notification_send(cpu_mask);
    #[cfg(feature = "ipi-bench")]
    crate::perf::ipi::run(cpu_mask);
    check_cooperative_tlb(online, bsp);
    check_mpk_return(online, bsp);
    check_ipi(online, bsp);
    check_pending_notifications(online, bsp);
}

/* Boot probe controls are indexed by CPU and remotely polled. Do not place
 * two CPUs' controls on one physical cache line. Assembly field offsets stay
 * unchanged; alignment only pads the element boundary.
 */
#[repr(C, align(64))]
pub(crate) struct UserControl {
    // Offsets are part of the temporary ring-3 assembly ABI in user.S.
    pub(crate) start: AtomicU64,
    pub(crate) cpu_id: AtomicU64,
    pub(crate) mpk_enabled: AtomicU64,
    pub(crate) notify_hold: AtomicU64,
    pub(crate) notify_entered: AtomicU64,
    pub(crate) notify_state: AtomicU64,
    pub(crate) irq_ready: AtomicU64,
    pub(crate) irq_release: AtomicU64,
    pub(crate) irq_result: AtomicU64,
    pub(crate) handler_stack: AtomicU64,
    pub(crate) r3cpu: AtomicU64,
    pub(crate) send_target: AtomicU64,
    pub(crate) send_arm: AtomicU64,
    pub(crate) send_result: AtomicU64,
    pub(crate) notify_last_vector: AtomicU64,
    pub(crate) tlb_probe_arm: AtomicU64,
}

impl UserControl {
    const fn new() -> Self {
        Self {
            start: AtomicU64::new(0),
            cpu_id: AtomicU64::new(0),
            mpk_enabled: AtomicU64::new(0),
            notify_hold: AtomicU64::new(0),
            notify_entered: AtomicU64::new(0),
            notify_state: AtomicU64::new(0),
            irq_ready: AtomicU64::new(0),
            irq_release: AtomicU64::new(0),
            irq_result: AtomicU64::new(0),
            handler_stack: AtomicU64::new(0),
            r3cpu: AtomicU64::new(0),
            send_target: AtomicU64::new(0),
            send_arm: AtomicU64::new(0),
            send_result: AtomicU64::new(0),
            notify_last_vector: AtomicU64::new(0),
            tlb_probe_arm: AtomicU64::new(0),
        }
    }
}

const _: () = assert!(core::mem::offset_of!(UserControl, notify_hold) == 24);
const _: () = assert!(core::mem::offset_of!(UserControl, notify_entered) == 32);
const _: () = assert!(core::mem::offset_of!(UserControl, notify_state) == 40);
const _: () = assert!(core::mem::offset_of!(UserControl, irq_ready) == 48);
const _: () = assert!(core::mem::offset_of!(UserControl, irq_release) == 56);
const _: () = assert!(core::mem::offset_of!(UserControl, irq_result) == 64);
const _: () = assert!(core::mem::offset_of!(UserControl, handler_stack) == 72);
const _: () = assert!(core::mem::offset_of!(UserControl, r3cpu) == 80);
const _: () = assert!(core::mem::offset_of!(UserControl, send_target) == 88);
const _: () = assert!(core::mem::offset_of!(UserControl, send_arm) == 96);
const _: () = assert!(core::mem::offset_of!(UserControl, send_result) == 104);
const _: () = assert!(core::mem::offset_of!(UserControl, notify_last_vector) == 112);
const _: () = assert!(core::mem::offset_of!(UserControl, tlb_probe_arm) == 120);
const _: () = assert!(size_of::<UserControl>() == 128);
const _: () = assert!(align_of::<UserControl>() == 64);

#[unsafe(link_section = ".user_bss")]
pub(crate) static USER_CONTROLS: [UserControl; MAX_CPUS] = [const { UserControl::new() }; MAX_CPUS];
// Shared backing for the pinned test payload; current-CPU lookup is through
// the pointer in GS-selected InstanceCpuState, not an ID-indexed hot path. A Linux
// loader will bind the corresponding r3 per-CPU gflux_irq_state instead.
#[unsafe(link_section = ".user_bss")]
pub(crate) static USER_NOTIFICATIONS: [SoftUintr; MAX_CPUS] =
    [const { SoftUintr::new() }; MAX_CPUS];

const BENCHMARK_SOFT_VECTOR: u8 = 0;
const PENDING_TEST_SOFT_VECTOR: u8 = 2;
const TLB_TEST_OWNER: u64 = 1;

/// Boot-only observations, separate from live Linux state and hot protocols.
#[derive(Clone, Copy, Debug)]
struct BootFaultStats {
    faults: u64,
    completed: u64,
    minimum: u64,
    maximum: u64,
    total: u64,
}

impl BootFaultStats {
    const fn new() -> Self {
        Self {
            faults: 0,
            completed: 0,
            minimum: u64::MAX,
            maximum: 0,
            total: 0,
        }
    }
}

pub(crate) struct BootProbeState {
    pub(crate) ipi_count: CacheAligned<AtomicU64>,
    pub(crate) tlb_probe_entered: AtomicBool,
    pub(crate) tlb_probe_release: AtomicBool,
    pub(crate) mpk_app_ready: AtomicBool,
    // The CPU publishes once after the entire fault run is complete.
    fault_report: CacheAligned<OnceValue<BootFaultStats>>,
}

crate::cpu::percpu::def_percpu! {
    shared static BOOT: CacheAligned<BootProbeState> = CacheAligned::new(BootProbeState::new());
}

impl BootProbeState {
    const fn new() -> Self {
        Self {
            ipi_count: CacheAligned::new(AtomicU64::new(0)),
            tlb_probe_entered: AtomicBool::new(false),
            tlb_probe_release: AtomicBool::new(false),
            mpk_app_ready: AtomicBool::new(false),
            fault_report: CacheAligned::new(OnceValue::new()),
        }
    }
}
crate::cpu::percpu::def_percpu! {
    static FAULTS: (u64, BootFaultStats) = (0, BootFaultStats::new());
}

#[inline(always)]
pub(crate) fn local() -> &'static BootProbeState {
    BOOT.current()
}

#[inline(always)]
fn boot_remote(cpu: usize) -> &'static BootProbeState {
    unsafe { BOOT.remote(cpu) }
}

pub(crate) fn fault_started(timestamp: u64) {
    FAULTS.access().with_mut(|(start, stats)| {
        *start = timestamp;
        stats.faults += 1;
    });
}

pub(crate) fn fault_completed() {
    let now = rdtsc_end();
    let report = FAULTS.access().with_mut(|(start, stats)| {
        let elapsed = now - *start;
        stats.minimum = stats.minimum.min(elapsed);
        stats.maximum = stats.maximum.max(elapsed);
        stats.total += elapsed;
        stats.completed += 1;
        (stats.completed == FAULTS_PER_CPU).then_some(*stats)
    });
    if let Some(report) = report {
        local()
            .fault_report
            .publish(report)
            .expect("duplicate boot fault report");
    }
}

fn check_page_faults(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-monitor] page-fault delegation skipped (single r0cpu)");
        return;
    }

    let mut minimum = u64::MAX;
    let mut maximum = 0_u64;
    let mut total = 0_u64;
    let mut samples = 0_u64;
    for id in 0..logical_cpu_count().min(MAX_CPUS as u8) {
        if id == bsp_id || online_mask() & (1_u64 << id) == 0 {
            continue;
        }
        // Arm one AP at a time so the measurement does not include startup and
        // serial-console contention from every r0cpu faulting concurrently.
        USER_CONTROLS[usize::from(id)]
            .start
            .store(1, Ordering::Release);
        let remote = remote_state(usize::from(id));
        wait_until(|| boot_remote(remote.id()).fault_report.get().is_some());
        let report = boot_remote(remote.id()).fault_report.get().unwrap();
        assert_eq!(report.faults, FAULTS_PER_CPU);
        assert_eq!(report.completed, FAULTS_PER_CPU);
        minimum = minimum.min(report.minimum);
        maximum = maximum.max(report.maximum);
        total += report.total;
        samples += FAULTS_PER_CPU;
    }
    crate::println!(
        "[gflux-monitor] page-fault delegation passed: aps={} faults_per_ap={}",
        online - 1,
        FAULTS_PER_CPU
    );
    crate::println!(
        "[gflux-monitor] page-fault latency: samples={} min={} mean={} max={} cycles",
        samples,
        minimum,
        total / samples,
        maximum
    );
}

fn check_mpk_return(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-monitor] MPK return skipped (single r0cpu)");
        return;
    }
    for id in 0..MAX_CPUS as u8 {
        if id != bsp_id && online_mask() & (1_u64 << id) != 0 {
            wait_until(|| {
                boot_remote(usize::from(id))
                    .mpk_app_ready
                    .load(Ordering::Acquire)
            });
        }
    }
    crate::println!(
        "[gflux-monitor] MPK return policy passed: app_domain={}",
        crate::cpu::pkru::supported()
    );
}

fn check_cooperative_tlb(online_count: u8, bsp_id: u8) {
    if online_count <= 1 {
        return;
    }
    let targets = online_mask() & !(1_u64 << bsp_id);
    for (id, control) in USER_CONTROLS.iter().enumerate() {
        if targets & (1_u64 << id) != 0 {
            control.tlb_probe_arm.store(1, Ordering::Release);
        }
    }
    for id in 0..MAX_CPUS {
        if targets & (1_u64 << id) != 0 {
            wait_until(|| boot_remote(id).tlb_probe_entered.load(Ordering::Acquire));
        }
    }
    // Every target is now inside a CPL0 interrupt gate with hardware IF=0.
    // This can finish only via polling, not by servicing the pending IPI.
    synchronize_mappings(targets);
    for id in 0..MAX_CPUS {
        if targets & (1_u64 << id) != 0 {
            boot_remote(id)
                .tlb_probe_release
                .store(true, Ordering::Release);
        }
    }
    crate::println!(
        "[gflux-monitor] cooperative TLB shootdown passed: cli_waiters={}",
        targets.count_ones()
    );
}

fn check_local_tlb_fence() {
    let _irq = crate::cpu::irq::IrqSave::new();
    let current = local_state().id();
    let spaces = AddressSpaceTable::<1>::new();
    let root = crate::mm::tlb::current_root();
    let handle = spaces.create(TLB_TEST_OWNER, root).unwrap();
    let online = online_mask();
    {
        let _coordinator = TLB_COORDINATOR.lock_with(poll_tlb_request);
        let requests: [u64; MAX_CPUS] = core::array::from_fn(|id| {
            if online & (1_u64 << id) != 0 {
                tlb_mailbox(id).request.generation.load(Ordering::Acquire)
            } else {
                0
            }
        });
        // No registered PCID is required: the conservative local fallback
        // is valid too. Holding the coordinator makes accidental reacquisition
        // fail the boot timeout instead of silently passing an uncontended test.
        synchronize_tlb(
            1_u64 << current,
            crate::mm::tlb::Invalidation::Private {
                owner: TLB_TEST_OWNER,
                handle: handle.to_raw(),
                root,
                generation: 1,
                start: 0,
                end: PAGE_SIZE as u64,
            },
        );
        for (id, generation) in requests.into_iter().enumerate() {
            if online & (1_u64 << id) != 0 {
                assert_eq!(
                    tlb_mailbox(id).request.generation.load(Ordering::Acquire),
                    generation
                );
            }
        }
    }
    spaces.destroy(handle).unwrap();
    crate::println!("[gflux-monitor] local TLB fence passed: coordinator_held=1 no_publication=1");
}

fn check_tlb_shootdown(online_count: u8, bsp_id: u8) {
    if online_count <= 1 {
        crate::println!("[gflux-monitor] TLB shootdown skipped (single r0cpu)");
        return;
    }

    let spaces = AddressSpaceTable::<1>::new();
    let handle = spaces
        .create(TLB_TEST_OWNER, crate::mm::tlb::current_root())
        .expect("failed to create TLB test address space");
    let online = online_mask();
    for id in 0..MAX_CPUS as u8 {
        if online & (1_u64 << id) != 0 {
            spaces.activate(handle, id).unwrap();
        }
    }
    let shootdown = spaces.page_table_changed(handle, bsp_id).unwrap();
    assert_eq!(shootdown.targets, online & !(1_u64 << bsp_id));

    let lapic = LocalApic::current();
    for id in 0..MAX_CPUS as u8 {
        if shootdown.targets & (1_u64 << id) == 0 {
            continue;
        }
        request_tlb_flush(&lapic, id, shootdown.generation);
    }
    for id in 0..MAX_CPUS as u8 {
        if shootdown.targets & (1_u64 << id) == 0 {
            continue;
        }
        wait_for_atomic(&tlb_mailbox(usize::from(id)).ack, shootdown.generation);
        spaces
            .acknowledge_tlb(handle, id, shootdown.generation)
            .unwrap();
    }
    assert_eq!(spaces.shootdown_pending(handle), Ok(0));
    for id in 0..MAX_CPUS as u8 {
        if online & (1_u64 << id) != 0 {
            spaces.deactivate(handle, id).unwrap();
        }
    }
    spaces.destroy(handle).unwrap();
    crate::println!(
        "[gflux-monitor] TLB shootdown passed: generation={} targets={:#x}",
        shootdown.generation,
        shootdown.targets
    );
}

fn check_ipi(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-monitor] ipi self-test skipped (single r0cpu)");
        return;
    }

    let lapic = LocalApic::current();
    let target = (0..logical_cpu_count().min(MAX_CPUS as u8))
        .find(|id| *id != bsp_id && online_mask() & (1_u64 << id) != 0)
        .expect("online AP missing");

    let target_index = usize::from(target);
    let before = boot_remote(target_index).ipi_count.load(Ordering::Acquire);
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    wait_for_count(target_index, before + 1);
    crate::println!("[gflux-monitor] ipi self-test passed: target={}", target);
}

/// Deterministically posts work while CPL3 is inside a notification handler.
/// Hardware IPIs arrive while the handler is held. They must retain pending
/// without admitting a nested handler until the software return enables it.
fn check_pending_notifications(online: u8, bsp_id: u8) {
    if online <= 1 {
        return;
    }
    let target = (0..MAX_CPUS as u8)
        .find(|id| *id != bsp_id && online_mask() & (1_u64 << id) != 0)
        .expect("online AP missing");
    let remote = remote_state(usize::from(target));
    let control = &USER_CONTROLS[usize::from(target)];
    let lapic = LocalApic::current();
    let completed = boot_remote(remote.id()).ipi_count.load(Ordering::Acquire);
    let entered = control.notify_entered.load(Ordering::Acquire);
    let generation = tlb_mailbox(remote.id()).ack.load(Ordering::Acquire) + 1;

    control.notify_hold.store(1, Ordering::Release);
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    wait_for_atomic(&control.notify_entered, entered + 1);

    // Reposting the active vector must survive; repeated pending posts must
    // coalesce. Also mix a distinct user vector with an r0-only TLB request.
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    // A privileged TLB kick must complete even while the user handler is
    // held. It must not consume or re-enable the software notification bits.
    request_tlb_flush(&lapic, target, generation);
    wait_for_atomic(&tlb_mailbox(remote.id()).ack, generation);
    assert_eq!(control.notify_entered.load(Ordering::Acquire), entered + 1);
    assert!(send_soft_notification(
        &lapic,
        target,
        PENDING_TEST_SOFT_VECTOR
    ));
    assert_eq!(
        boot_remote(remote.id()).ipi_count.load(Ordering::Acquire),
        completed
    );
    control.notify_hold.store(0, Ordering::Release);

    wait_for_atomic(&boot_remote(remote.id()).ipi_count, completed + 3);
    wait_for_atomic(&tlb_mailbox(remote.id()).ack, generation);
    assert_eq!(control.notify_entered.load(Ordering::Acquire), entered + 3);
    assert_eq!(remote.notify().pending(), 0);
    assert_eq!(remote.notify().state(), crate::abi::NOTIFY_ENABLED);
    crate::println!(
        "[gflux-monitor] pending notification passed: target={} handlers=3 reliable_ipi=1 tlb_generation={}",
        target,
        generation
    );
}

fn check_irq_enable(online: u8, bsp_id: u8) {
    if online <= 1 {
        return;
    }
    let lapic = LocalApic::current();
    for id in 0..MAX_CPUS as u8 {
        if id == bsp_id || online_mask() & (1_u64 << id) == 0 {
            continue;
        }
        let control = &USER_CONTROLS[usize::from(id)];
        let remote = remote_state(usize::from(id));
        wait_for_atomic(&control.irq_ready, 1);
        assert_eq!(remote.notify().state() & crate::abi::NOTIFY_ENABLED, 0);
        let completed = boot_remote(remote.id()).ipi_count.load(Ordering::Acquire);
        let generation = tlb_mailbox(remote.id()).ack.load(Ordering::Acquire) + 1;
        request_tlb_flush(&lapic, id, generation);
        wait_for_atomic(&tlb_mailbox(remote.id()).ack, generation);
        assert_eq!(remote.notify().state() & crate::abi::NOTIFY_ENABLED, 0);
        assert_eq!(
            boot_remote(remote.id()).ipi_count.load(Ordering::Acquire),
            completed
        );
        assert!(send_soft_notification(&lapic, id, BENCHMARK_SOFT_VECTOR));
        control.irq_release.store(1, Ordering::Release);
        wait_for_atomic(&control.irq_result, 1);
        assert_eq!(control.irq_result.load(Ordering::Acquire), 1);
        assert_eq!(
            boot_remote(remote.id()).ipi_count.load(Ordering::Acquire),
            completed + 1
        );
    }
    crate::println!(
        "[gflux-monitor] software IRQ enable passed: aps={} masked_arrivals=1",
        online - 1
    );
}

fn check_notification_send(cpu_mask: u64) {
    let count = cpu_mask.count_ones() as usize;
    if count == 0 {
        return;
    }
    for (source, control) in USER_CONTROLS.iter().enumerate() {
        if cpu_mask & (1_u64 << source) == 0 {
            continue;
        }
        let logical = control.r3cpu.load(Ordering::Acquire) as usize;
        let destination_logical = (logical + 1) % count;
        let destination = usize::from(remote_state(source).target(destination_logical));
        let before = boot_remote(destination).ipi_count.load(Ordering::Acquire);
        let expected = before + if destination == source { 2 } else { 1 };
        control
            .send_target
            .store(destination_logical as u64, Ordering::Relaxed);
        control.send_arm.store(1, Ordering::Release);
        wait_for_atomic(&control.send_result, 1);
        assert_eq!(control.send_result.load(Ordering::Acquire), 1);
        wait_for_count(destination, expected);
        assert_eq!(
            USER_CONTROLS[destination]
                .notify_last_vector
                .load(Ordering::Acquire),
            u64::from(NOTIFY_TIMER)
        );
    }
    crate::println!(
        "[gflux-monitor] notification send gate passed: cpus={} timer_vector=1",
        count
    );
}

fn wait_for_count(index: usize, expected: u64) {
    wait_for_atomic(&boot_remote(index).ipi_count, expected);
}

fn wait_for_atomic(counter: &AtomicU64, expected: u64) {
    wait_until(|| counter.load(Ordering::Acquire) >= expected);
}

fn wait_until(mut ready: impl FnMut() -> bool) {
    let mut remaining = AP_START_TIMEOUT;
    while !ready() && remaining != 0 {
        core::hint::spin_loop();
        remaining -= 1;
    }
    assert!(ready(), "boot handshake timed out");
}

#[cfg(feature = "ipi-bench")]
pub(crate) fn direct_ipi_peers(cpu_mask: u64) -> Option<(u64, u64, usize)> {
    if cpu_mask.count_ones() < 2 {
        return None;
    }
    let sender = cpu_mask.trailing_zeros() as usize;
    let receiver = (cpu_mask & !(1_u64 << sender)).trailing_zeros() as usize;
    assert_ne!(sender, receiver, "direct IPI benchmark must cross r0cpus");
    let sender_logical = USER_CONTROLS[sender].r3cpu.load(Ordering::Acquire);
    let receiver_logical = USER_CONTROLS[receiver].r3cpu.load(Ordering::Acquire);
    assert!(sender_logical < MAX_CPUS as u64 && receiver_logical < MAX_CPUS as u64);
    assert_eq!(
        remote_state(sender).target(receiver_logical as usize),
        receiver as u8
    );
    USER_CONTROLS[sender]
        .send_target
        .store(receiver_logical, Ordering::Release);
    Some((sender_logical, receiver_logical, receiver))
}

const PAGE_TABLE_ENTRIES: usize = 512;
const ALTERNATE_PCID: u16 = 1;
const TEST_OWNER: u64 = 1;
const TEST_R0CPU: u8 = 0;
unsafe extern "C" {
    static pml4_table: u64;
    static mut alternate_pml4_table: u64;
}

fn check_address_spaces() -> TlbCapabilities {
    let caps = capabilities();
    let original_root = current_root();
    let alternate_root =
        crate::mm::layout::kernel_physical(core::ptr::addr_of_mut!(alternate_pml4_table) as u64);

    unsafe {
        copy_nonoverlapping(
            core::ptr::addr_of!(pml4_table),
            core::ptr::addr_of_mut!(alternate_pml4_table),
            PAGE_TABLE_ENTRIES,
        );
    }

    let spaces = AddressSpaceTable::<2>::new();
    let original = spaces
        .create(TEST_OWNER, original_root)
        .expect("failed to create original address space");
    let alternate = spaces
        .create(TEST_OWNER, alternate_root)
        .expect("failed to create alternate address space");

    if caps.pcid {
        enable_pcid();
    }
    let alternate_frame = spaces
        .activate(alternate, TEST_R0CPU)
        .expect("failed to activate alternate address space");
    unsafe { load_cr3(alternate_frame, if caps.pcid { ALTERNATE_PCID } else { 0 }) };
    assert_eq!(current_root(), alternate_root);
    spaces.deactivate(alternate, TEST_R0CPU).unwrap();

    let original_frame = spaces
        .activate(original, TEST_R0CPU)
        .expect("failed to reactivate original address space");
    unsafe { load_cr3(original_frame, 0) };
    assert_eq!(current_root(), original_root);
    spaces.deactivate(original, TEST_R0CPU).unwrap();

    if caps.pcid && caps.invpcid {
        invalidate_pcid(ALTERNATE_PCID);
    }
    spaces.destroy(alternate).unwrap();
    spaces.destroy(original).unwrap();
    caps
}
