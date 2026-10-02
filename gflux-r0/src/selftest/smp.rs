//! Bootstrap protocol tests and their CPU-local / cross-CPU evidence.
//! Included as smp::selftest to keep white-box access private to the SMP owner.
use super::*;
use gflux_r0::address_space::AddressSpaceTable;
use gflux_r0::sync::OnceValue;

/* Boot probe controls are indexed by CPU and remotely polled. Do not place
 * two CPUs' controls on one physical cache line. Assembly field offsets stay
 * unchanged; alignment only pads the element boundary.
 */
#[repr(C, align(64))]
pub(super) struct UserControl {
    // Offsets are part of the temporary ring-3 assembly ABI in user.S.
    pub(super) start: AtomicU64,
    pub(super) cpu_id: AtomicU64,
    pub(super) mpk_enabled: AtomicU64,
    pub(super) notify_hold: AtomicU64,
    pub(super) notify_entered: AtomicU64,
    pub(super) notify_state: AtomicU64,
    pub(super) irq_ready: AtomicU64,
    pub(super) irq_release: AtomicU64,
    pub(super) irq_result: AtomicU64,
    pub(super) handler_stack: AtomicU64,
    pub(super) logical_id: AtomicU64,
    pub(super) send_target: AtomicU64,
    pub(super) send_arm: AtomicU64,
    pub(super) send_result: AtomicU64,
    pub(super) notify_last_vector: AtomicU64,
    pub(super) tlb_probe_arm: AtomicU64,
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
            logical_id: AtomicU64::new(0),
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
const _: () = assert!(core::mem::offset_of!(UserControl, logical_id) == 80);
const _: () = assert!(core::mem::offset_of!(UserControl, send_target) == 88);
const _: () = assert!(core::mem::offset_of!(UserControl, send_arm) == 96);
const _: () = assert!(core::mem::offset_of!(UserControl, send_result) == 104);
const _: () = assert!(core::mem::offset_of!(UserControl, notify_last_vector) == 112);
const _: () = assert!(core::mem::offset_of!(UserControl, tlb_probe_arm) == 120);
const _: () = assert!(size_of::<UserControl>() == 128);
const _: () = assert!(align_of::<UserControl>() == 64);

#[unsafe(link_section = ".user_bss")]
pub(super) static USER_CONTROLS: [UserControl; MAX_CPUS] = [const { UserControl::new() }; MAX_CPUS];
// Shared backing for the pinned test payload; current-CPU lookup is through
// the pointer in GS-selected PerCpuState, not an ID-indexed hot path. A Linux
// loader will bind the corresponding r3 per-CPU gflux_irq_state instead.
#[unsafe(link_section = ".user_bss")]
pub(super) static USER_NOTIFICATIONS: [SoftUintr; MAX_CPUS] =
    [const { SoftUintr::new() }; MAX_CPUS];

const BENCHMARK_SOFT_VECTOR: u8 = 0;
const PENDING_TEST_SOFT_VECTOR: u8 = 2;
const TLB_SELF_TEST_OWNER: u64 = 1;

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

pub(super) struct BootProbeState {
    pub(super) ipi_count: CacheAligned<AtomicU64>,
    pub(super) tlb_probe_entered: AtomicBool,
    pub(super) tlb_probe_release: AtomicBool,
    pub(super) mpk_app_ready: AtomicBool,
    // The worker publishes once after the entire fault run is complete.
    fault_report: CacheAligned<OnceValue<BootFaultStats>>,
}

crate::percpu::def_percpu! {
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
crate::percpu::def_percpu! {
    static FAULTS: (u64, BootFaultStats) = (0, BootFaultStats::new());
}

#[inline(always)]
pub(super) fn local() -> &'static BootProbeState {
    BOOT.current()
}
#[inline(always)]
pub(super) fn boot_remote(cpu: usize) -> &'static BootProbeState {
    unsafe { BOOT.remote(cpu) }
}

pub(super) fn fault_started(timestamp: u64) {
    FAULTS.access().with_mut(|(start, stats)| {
        *start = timestamp;
        stats.faults += 1;
    });
}
pub(super) fn fault_completed() {
    let now = rdtsc_end();
    let report = FAULTS.access().with_mut(|(start, stats)| {
        let elapsed = now - *start;
        stats.minimum = stats.minimum.min(elapsed);
        stats.maximum = stats.maximum.max(elapsed);
        stats.total += elapsed;
        stats.completed += 1;
        (stats.completed == FAULTS_PER_WORKER).then_some(*stats)
    });
    if let Some(report) = report {
        local()
            .fault_report
            .publish(report)
            .expect("duplicate boot fault report");
    }
}

pub fn page_fault_self_test(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-r0] page-fault delegation skipped (single vCPU)");
        return;
    }

    let mut minimum = u64::MAX;
    let mut maximum = 0_u64;
    let mut total = 0_u64;
    let mut samples = 0_u64;
    for id in 0..logical_cpu_count().min(MAX_CPUS as u8) {
        if id == bsp_id || ONLINE_MASK.load(Ordering::Acquire) & (1_u64 << id) == 0 {
            continue;
        }
        // Arm one AP at a time so the measurement does not include startup and
        // serial-console contention from every vCPU faulting concurrently.
        USER_CONTROLS[usize::from(id)]
            .start
            .store(1, Ordering::Release);
        let remote = remote_state(usize::from(id));
        wait_until(|| boot_remote(remote.id()).fault_report.get().is_some());
        let report = boot_remote(remote.id()).fault_report.get().unwrap();
        assert_eq!(report.faults, FAULTS_PER_WORKER);
        assert_eq!(report.completed, FAULTS_PER_WORKER);
        minimum = minimum.min(report.minimum);
        maximum = maximum.max(report.maximum);
        total += report.total;
        samples += FAULTS_PER_WORKER;
    }
    crate::println!(
        "[gflux-r0] page-fault delegation passed: aps={} faults_per_ap={}",
        online - 1,
        FAULTS_PER_WORKER
    );
    crate::println!(
        "[gflux-r0] page-fault latency: samples={} min={} mean={} max={} cycles",
        samples,
        minimum,
        total / samples,
        maximum
    );
}

pub fn mpk_return_self_test(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-r0] MPK return skipped (single vCPU)");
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
        "[gflux-r0] MPK return policy passed: app_domain={}",
        crate::pkru::supported()
    );
}

pub fn cooperative_tlb_self_test(online_count: u8, bsp_id: u8) {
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
        "[gflux-r0] cooperative TLB shootdown passed: cli_waiters={}",
        targets.count_ones()
    );
}

pub fn local_tlb_fence_self_test() {
    let _irq = crate::irq::IrqSave::new();
    let current = local_state().id();
    let spaces = AddressSpaceTable::<1>::new();
    let root = crate::tlb::current_root();
    let handle = spaces.create(TLB_SELF_TEST_OWNER, root).unwrap();
    let online = online_mask();
    {
        let _coordinator = TLB_COORDINATOR.lock_with(poll_tlb_request);
        let requests: [u64; MAX_CPUS] = core::array::from_fn(|id| {
            if online & (1_u64 << id) != 0 {
                remote_state(id)
                    .tlb
                    .request
                    .generation
                    .load(Ordering::Acquire)
            } else {
                0
            }
        });
        // No registered PCID is required: the conservative local fallback
        // is valid too. Holding the coordinator makes accidental reacquisition
        // fail the boot timeout instead of silently passing an uncontended test.
        synchronize_tlb(
            1_u64 << current,
            crate::tlb::Invalidation::Private {
                owner: TLB_SELF_TEST_OWNER,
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
                    remote_state(id)
                        .tlb
                        .request
                        .generation
                        .load(Ordering::Acquire),
                    generation
                );
            }
        }
    }
    spaces.destroy(handle).unwrap();
    crate::println!("[gflux-r0] local TLB fence passed: coordinator_held=1 no_publication=1");
}

pub fn tlb_shootdown_self_test(online_count: u8, bsp_id: u8) {
    if online_count <= 1 {
        crate::println!("[gflux-r0] TLB shootdown skipped (single vCPU)");
        return;
    }

    let spaces = AddressSpaceTable::<1>::new();
    let handle = spaces
        .create(TLB_SELF_TEST_OWNER, crate::tlb::current_root())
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
        wait_for_atomic(&remote_state(usize::from(id)).tlb.ack, shootdown.generation);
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
        "[gflux-r0] TLB shootdown passed: generation={} targets={:#x}",
        shootdown.generation,
        shootdown.targets
    );
}

pub fn ipi_self_test(online: u8, bsp_id: u8) {
    if online <= 1 {
        crate::println!("[gflux-r0] ipi self-test skipped (single vCPU)");
        return;
    }

    let lapic = LocalApic::current();
    let target = (0..logical_cpu_count().min(MAX_CPUS as u8))
        .find(|id| *id != bsp_id && ONLINE_MASK.load(Ordering::Acquire) & (1_u64 << id) != 0)
        .expect("online AP missing");

    let target_index = usize::from(target);
    let before = boot_remote(target_index).ipi_count.load(Ordering::Acquire);
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    wait_for_count(target_index, before + 1);
    crate::println!("[gflux-r0] ipi self-test passed: target={}", target);
}

/// Deterministically posts work while CPL3 is inside a notification handler.
/// Hardware IPIs arrive while the handler is held. They must retain pending
/// without admitting a nested handler until the software return enables it.
pub fn pending_notification_self_test(online: u8, bsp_id: u8) {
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
    let generation = remote.tlb.ack.load(Ordering::Acquire) + 1;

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
    wait_for_atomic(&remote.tlb.ack, generation);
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
    wait_for_atomic(&remote.tlb.ack, generation);
    assert_eq!(control.notify_entered.load(Ordering::Acquire), entered + 3);
    assert_eq!(remote.notify().pending(), 0);
    assert_eq!(remote.notify().state(), gflux_r0::abi::NOTIFY_ENABLED);
    crate::println!(
        "[gflux-r0] pending notification passed: target={} handlers=3 reliable_ipi=1 tlb_generation={}",
        target,
        generation
    );
}

pub fn irq_enable_self_test(online: u8, bsp_id: u8) {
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
        assert_eq!(remote.notify().state() & gflux_r0::abi::NOTIFY_ENABLED, 0);
        let completed = boot_remote(remote.id()).ipi_count.load(Ordering::Acquire);
        let generation = remote.tlb.ack.load(Ordering::Acquire) + 1;
        request_tlb_flush(&lapic, id, generation);
        wait_for_atomic(&remote.tlb.ack, generation);
        assert_eq!(remote.notify().state() & gflux_r0::abi::NOTIFY_ENABLED, 0);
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
        "[gflux-r0] software IRQ enable passed: aps={} masked_arrivals=1",
        online - 1
    );
}

pub fn notification_send_self_test(worker_mask: u64) {
    let count = worker_mask.count_ones() as usize;
    if count == 0 {
        return;
    }
    for (source, control) in USER_CONTROLS.iter().enumerate() {
        if worker_mask & (1_u64 << source) == 0 {
            continue;
        }
        let logical = control.logical_id.load(Ordering::Acquire) as usize;
        let destination_logical = (logical + 1) % count;
        let destination = usize::from(
            remote_state(source).binding.notify_targets[destination_logical]
                .load(Ordering::Acquire),
        );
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
            GFLUX_TIMER_SOFT_VECTOR
        );
    }
    crate::println!(
        "[gflux-r0] notification send gate passed: workers={} timer_vector=1",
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
pub(crate) fn direct_ipi_peers(worker_mask: u64) -> Option<(u64, u64, usize)> {
    if worker_mask.count_ones() < 2 {
        return None;
    }
    let sender = worker_mask.trailing_zeros() as usize;
    let receiver = (worker_mask & !(1_u64 << sender)).trailing_zeros() as usize;
    assert_ne!(sender, receiver, "direct IPI benchmark must cross vCPUs");
    let sender_logical = USER_CONTROLS[sender].logical_id.load(Ordering::Acquire);
    let receiver_logical = USER_CONTROLS[receiver].logical_id.load(Ordering::Acquire);
    assert!(sender_logical < MAX_CPUS as u64 && receiver_logical < MAX_CPUS as u64);
    assert_eq!(
        remote_state(sender).binding.notify_targets[receiver_logical as usize]
            .load(Ordering::Acquire),
        receiver as u8
    );
    USER_CONTROLS[sender]
        .send_target
        .store(receiver_logical, Ordering::Release);
    Some((sender_logical, receiver_logical, receiver))
}
