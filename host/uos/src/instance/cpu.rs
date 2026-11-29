//! Instance CPU resources and the endpoints accessible to remote producers.
use crate::MAX_CPUS;
use crate::boot::cpu_assignment::{CpuAssignment, UNASSIGNED_HOST_CPU};
use crate::boot::handoff::USER_NOTIFICATIONS;
use crate::mm::layout::direct_address;
use crate::sync::once::OnceValue;
use crate::{
    boot::BootArena,
    cpu::percpu::{Affine, LocalGuard},
    cpu::smp,
};
use crate::{cpu::deadline::DeadlineTimer, cpu::notify::NotifyState, sync::lock::CacheAligned};
use core::alloc::Layout;
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU64, Ordering};
use gflux_abi::uos::return_path::Registration;
/// Boot configuration is published once; only endpoint lifecycle and actual
/// cross-CPU notification/timer state remain atomic.
struct Placement {
    owner: u64,
    logical: u8,
    targets: [u8; MAX_CPUS],
}

#[derive(Clone, Copy)]
pub(crate) struct BootContext {
    pub entry: u64,
    pub info: u64,
}

struct NotificationRoute {
    notify: AtomicPtr<NotifyState>,
    ready: AtomicBool,
}

struct CpuTimer {
    active: AtomicU64,
    deadline: AtomicPtr<DeadlineTimer>,
}

pub(crate) struct Endpoint {
    vm_cpu: OnceValue<usize>,
    placement: OnceValue<Placement>,
    boot: OnceValue<BootContext>,
    started: AtomicBool,
    retired_probe: AtomicBool,
    notification: CacheAligned<NotificationRoute>,
    timer: CacheAligned<CpuTimer>,
}
const _: () = assert!(size_of::<CacheAligned<NotificationRoute>>() == 64);
const _: () = assert!(size_of::<CacheAligned<CpuTimer>>() == 64);
impl Endpoint {
    pub(crate) const fn new() -> Self {
        Self {
            vm_cpu: OnceValue::new(),
            placement: OnceValue::new(),
            boot: OnceValue::new(),
            started: AtomicBool::new(false),
            retired_probe: AtomicBool::new(false),
            notification: CacheAligned::new(NotificationRoute {
                notify: AtomicPtr::new(core::ptr::null_mut()),
                ready: AtomicBool::new(false),
            }),
            timer: CacheAligned::new(CpuTimer {
                active: AtomicU64::new(0),
                deadline: AtomicPtr::new(core::ptr::null_mut()),
            }),
        }
    }

    pub(crate) fn bind_vm_cpu(&self, cpu: usize) {
        assert!(self.vm_cpu.publish(cpu).is_ok(), "VM CPU already assigned");
        let address = core::ptr::from_ref(&USER_NOTIFICATIONS[cpu]) as u64;
        self.notification.notify.store(
            crate::mm::layout::physical_pointer(crate::mm::layout::probe_physical(address)),
            Ordering::Relaxed,
        );
    }

    pub(crate) fn bind(&self, assignment: CpuAssignment, logical: u8) {
        let placement = Placement {
            owner: assignment.owner as u64,
            logical,
            targets: assignment.notification_targets::<MAX_CPUS>().unwrap(),
        };
        assert!(
            self.placement.publish(placement).is_ok(),
            "CPU placement already assigned"
        );
    }

    pub(crate) fn retire_probe(&self) {
        self.retired_probe.store(true, Ordering::Release);
    }

    pub(crate) fn owner(&self) -> u64 {
        if self.retired_probe.load(Ordering::Acquire) {
            return 0;
        }
        self.placement.get().map_or(0, |p| p.owner)
    }

    pub(crate) fn id(&self) -> usize {
        self.vm_cpu.get().copied().unwrap_or(0)
    }

    pub(crate) fn logical_id(&self) -> u8 {
        self.placement
            .get()
            .map_or(UNASSIGNED_HOST_CPU, |p| p.logical)
    }

    pub(crate) fn target(&self, logical: usize) -> u8 {
        self.placement
            .get()
            .map_or(UNASSIGNED_HOST_CPU, |p| p.targets[logical])
    }

    pub(crate) fn prepare_boot(&self, boot: BootContext) {
        assert!(
            self.boot.publish(boot).is_ok(),
            "CPU boot already published"
        );
    }

    pub(crate) fn boot_pending(&self) -> bool {
        self.boot.get().is_some() && !self.started.load(Ordering::Acquire)
    }

    pub(crate) fn take_boot(&self) -> Option<BootContext> {
        let boot = *self.boot.get()?;
        if self.started.swap(true, Ordering::AcqRel) {
            None
        } else {
            Some(boot)
        }
    }

    pub(crate) fn notify(&self) -> &NotifyState {
        let ptr = self.notification.notify.load(Ordering::Relaxed);
        assert!(!ptr.is_null());
        unsafe { &*ptr }
    }

    pub(crate) fn ready(&self) -> bool {
        self.notification.ready.load(Ordering::Acquire)
    }

    pub(crate) fn set_ready(&self, ready: bool) {
        self.notification.ready.store(ready, Ordering::Release);
    }

    pub(crate) fn set_notify(&self, ptr: *mut NotifyState) {
        self.notification.notify.store(ptr, Ordering::Release);
    }

    pub(crate) fn active(&self) -> bool {
        self.timer.active.load(Ordering::Acquire) != 0
    }

    pub(crate) fn set_active(&self, active: bool) {
        self.timer
            .active
            .store(u64::from(active), Ordering::Release);
    }

    pub(crate) fn pending(&self) -> bool {
        self.active() && self.notify().pending() != 0
    }

    pub(crate) fn poll_timer(&self, now: u64) -> bool {
        if !self.active() {
            return false;
        }
        let ptr = self.timer.deadline.load(Ordering::Acquire);
        if unsafe { ptr.as_ref() }.is_some_and(|t| t.poll(now)) {
            assert!(
                self.notify()
                    .notify(1_u64 << gflux_abi::uos::notify::NOTIFY_TIMER)
            );
            true
        } else {
            false
        }
    }

    pub(crate) fn disarm_timer(&self, now: u64) {
        if let Some(timer) = unsafe { self.timer.deadline.load(Ordering::Acquire).as_ref() } {
            timer.arm(now, 0);
        }
    }

    pub(crate) fn register_timer(&self, ptr: *mut DeadlineTimer) -> Result<(), *mut DeadlineTimer> {
        self.timer
            .deadline
            .compare_exchange(
                core::ptr::null_mut(),
                ptr,
                Ordering::Release,
                Ordering::Relaxed,
            )
            .map(|_| ())
    }
}

pub(crate) struct InstanceCpu {
    instance: &'static super::Instance,
    slot: usize,
    pub(crate) state: Endpoint,
    local: Affine<super::registration::LocalState>,
    active: Affine<u64>,
    returns: Affine<Option<Registration>>,
    context: Affine<crate::sched::context::RunState>,
    xstate: u64,
    pcid: Affine<crate::mm::pcid::PcidCache<8>>,
    pcid_base: Option<u16>,
}

impl InstanceCpu {
    pub(crate) fn new(
        arena: &mut BootArena,
        instance: &'static super::Instance,
        vm_cpu: usize,
        slot: usize,
    ) -> Self {
        let pa = arena.alloc(Layout::from_size_align(4096, 4096).unwrap(), true);
        let state = Endpoint::new();
        state.bind_vm_cpu(vm_cpu);
        let logical = (instance.cpu_mask() & ((1_u64 << vm_cpu) - 1)).count_ones() as u8;
        state.bind(
            CpuAssignment {
                owner: instance.id().raw() as u32,
                host_cpu_mask: instance.cpu_mask(),
            },
            logical,
        );
        Self {
            instance,
            slot,
            state,
            local: Affine::new(super::registration::LocalState::new()),
            active: Affine::new(0),
            returns: Affine::new(None),
            context: Affine::new(crate::sched::context::RunState::ReadyToBoot),
            xstate: direct_address(pa),
            pcid: Affine::new(crate::mm::pcid::PcidCache::new()),
            pcid_base: crate::mm::pcid::resident_base(slot),
        }
    }

    pub(crate) fn owner(&self) -> u64 {
        self.instance.id().raw()
    }

    pub(crate) fn instance(&self) -> &'static super::Instance {
        self.instance
    }

    pub(crate) fn slot(&self) -> usize {
        self.slot
    }

    fn guard<T>(&'static self, cell: &'static Affine<T>) -> LocalGuard<'static, T> {
        debug_assert_eq!(self.state.id(), smp::local_state().id());
        // SAFETY: InstanceCpu is pinned to its VM CPU. IRQ scope and checked
        // short borrows prevent simultaneous owner access, also when suspended.
        unsafe { cell.access() }
    }

    pub(crate) fn local(&'static self) -> LocalGuard<'static, super::registration::LocalState> {
        self.guard(&self.local)
    }

    pub(crate) fn active(&'static self) -> LocalGuard<'static, u64> {
        self.guard(&self.active)
    }

    pub(crate) fn returns(&'static self) -> LocalGuard<'static, Option<Registration>> {
        self.guard(&self.returns)
    }

    pub(crate) fn context(&'static self) -> LocalGuard<'static, crate::sched::context::RunState> {
        self.guard(&self.context)
    }

    pub(crate) fn pcid(&'static self) -> LocalGuard<'static, crate::mm::pcid::PcidCache<8>> {
        self.guard(&self.pcid)
    }

    pub(crate) fn pcid_base(&self) -> Option<u16> {
        self.pcid_base
    }

    pub(crate) fn xstate(&self) -> u64 {
        self.xstate
    }
}
