use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU8, AtomicU64, Ordering, compiler_fence};

use gflux_r0::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS};
use gflux_r0::abi::{NOTIFY_TIMER, NOTIFY_VECTOR, SyntheticUintrFrame};
use gflux_r0::context::{self, GuestContext};
use gflux_r0::cpu_alloc::{R0CpuLease, UNASSIGNED_R0_CPU};
use gflux_r0::mailbox::CONTROL_CPU_READY;
use gflux_r0::mpk::{GFLUX_APP_PKEY, GFLUX_APP_PKRU, GFLUX_KERNEL_PKRU, pte_with_key};
use gflux_r0::notify::SoftUintr;
use gflux_r0::paging::{PAGE_TABLE_ENTRIES, validate_lent_page_table_prefix};
use gflux_r0::sync::CacheAligned;
use gflux_r0::timer::DeadlineTimer;

use crate::boot_tests::{self, FAULTS_PER_CPU, USER_CONTROLS, USER_NOTIFICATIONS};

use crate::MAX_CPUS;
use crate::lapic::LocalApic;
use crate::perf::clock::rdtsc_begin;

const AP_TRAMPOLINE_PA: usize = 0x8000;
const AP_STARTUP_VECTOR: u8 = (AP_TRAMPOLINE_PA >> 12) as u8;
const AP_STACK_SIZE: usize = 32 * 1024;
const USER_STACK_SIZE: usize = 16 * 1024;
const AP_STARTUP_RETRY_US: u64 = 20;
const AP_ONLINE_TIMEOUT_SECONDS: u64 = 5;
const HUGE_PAGE_SHIFT: u32 = 21;
const PAGE_SHIFT: u32 = 12;
const PAGE_SIZE: usize = 1 << PAGE_SHIFT;
const PAGE_TABLE_ENTRY_SIZE: u64 = size_of::<u64>() as u64;
const DELEGATED_FAULT_BASE: u64 = 8 * 1024 * 1024;
const SHARED_PT_ALIAS_BASE: u64 = 6 * 1024 * 1024;
const DELEGATED_DATA_FRAME_BASE: u64 = 64 * 1024 * 1024;
const DELEGATED_DATA_FRAME_STRIDE: u64 = 1 << HUGE_PAGE_SHIFT;
const PAGE_PRESENT: u64 = 1 << 0;
const PAGE_WRITABLE: u64 = 1 << 1;
const PAGE_USER: u64 = 1 << 2;
const PAGE_NO_EXECUTE: u64 = 1 << 63;
const DELEGATED_PAGE_FLAGS: u64 = PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER | PAGE_NO_EXECUTE;
const PF_ERROR_PRESENT: u64 = 1 << 0;
const PF_ERROR_WRITE: u64 = 1 << 1;
const PF_ERROR_USER: u64 = 1 << 2;
const PF_ERROR_CLASS_MASK: u64 = PF_ERROR_PRESENT | PF_ERROR_WRITE | PF_ERROR_USER;
const PF_USER_READ_NOT_PRESENT: u64 = PF_ERROR_USER;
pub const TLB_SHOOTDOWN_VECTOR: u8 = 0xef;
const CONTROL_TLB_POLL_TEST: u64 = 2;
const RFLAGS_INTERRUPT_ENABLE: u64 = 1 << 9;
const CPUID_TOPOLOGY_LEAF: u32 = 0x0b;
const CPUID_LEVEL_TYPE_SHIFT: u32 = 8;
const CPUID_LEVEL_TYPE_MASK: u32 = 0xff;
const CPUID_CORE_LEVEL_TYPE: u32 = 2;
const CPUID_MAX_LOGICAL_SHIFT: u32 = 16;
const CPUID_MAX_LOGICAL_MASK: u32 = 0xff;
const USER_STACK_ALIGNMENT: u64 = 16;

#[repr(C, align(4096))]
struct ApStacks([u8; MAX_CPUS * AP_STACK_SIZE]);

#[repr(C, align(4096))]
struct UserStacks([u8; MAX_CPUS * USER_STACK_SIZE]);

static mut AP_STACKS: ApStacks = ApStacks([0; MAX_CPUS * AP_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static mut USER_STACKS: UserStacks = UserStacks([0; MAX_CPUS * USER_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static mut HANDLER_STACKS: UserStacks = UserStacks([0; MAX_CPUS * USER_STACK_SIZE]);
static ONLINE_MASK: AtomicU64 = AtomicU64::new(0);
// One admitted R3 Linux instance owns the r0cpu lease. Keep its MPK policy
// in R0, not in writable R3 TLS. The unconfigured state filters by default.
#[repr(u8)]
#[derive(Clone, Copy, Eq, PartialEq)]
enum MpkMode {
    Unconfigured,
    Off,
    On,
}
static BOOT_MPK_MODE: AtomicU8 = AtomicU8::new(MpkMode::Unconfigured as u8);
fn linux_mpk_mode() -> &'static AtomicU8 {
    if crate::instance::active() {
        crate::instance::mpk_mode(current_owner()).unwrap_or(&BOOT_MPK_MODE)
    } else {
        &BOOT_MPK_MODE
    }
}

pub(super) fn linux_mpk_filter() -> bool {
    linux_mpk_mode().load(Ordering::Acquire) != MpkMode::Off as u8
}

pub(super) fn configure_linux_mpk(enabled: u64) -> i64 {
    let requested = match enabled {
        0 => MpkMode::Off,
        1 if crate::pkru::supported() => MpkMode::On,
        _ => return GATE_INVALID_ARGUMENT,
    };
    match linux_mpk_mode().compare_exchange(
        MpkMode::Unconfigured as u8,
        requested as u8,
        Ordering::AcqRel,
        Ordering::Acquire,
    ) {
        Ok(_) => {
            crate::println!(
                "[gflux-r0] Linux instance MPK filter: {}",
                if requested == MpkMode::On {
                    "on"
                } else {
                    "off"
                }
            );
            GATE_SUCCESS
        }
        Err(existing) if existing == requested as u8 => GATE_SUCCESS,
        Err(_) => GATE_PERMISSION_DENIED,
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct InterruptFrame {
    // Field order must match the push sequence in GFLUX_INTERRUPT_ENTRY.
    r15: u64,
    r14: u64,
    r13: u64,
    r12: u64,
    r11: u64,
    pub(super) r10: u64,
    r9: u64,
    r8: u64,
    pub(super) rdi: u64,
    pub(super) rsi: u64,
    rbp: u64,
    rbx: u64,
    pub(super) rdx: u64,
    rcx: u64,
    pub(super) rax: u64,
    rip: u64,
    pub(super) cs: u64,
    rflags: u64,
    rsp: u64,
    ss: u64,
}

impl InterruptFrame {
    pub(crate) fn boot(entry: u64, stack: u64, argument: u64) -> Self {
        Self {
            rip: entry,
            rsp: stack,
            rdi: argument,
            rflags: 0x202,
            cs: crate::gdt::USER_CODE_SELECTOR,
            ss: crate::gdt::USER_DATA_SELECTOR,
            ..Self::default()
        }
    }

    pub(super) fn instruction_pointer(&self) -> u64 {
        self.rip
    }

    pub(super) fn restore_context(&mut self, target: &gflux_r0::return_path::ReturnContext) {
        // Both representations start with the same 15 GPRs.
        unsafe {
            core::ptr::copy_nonoverlapping(
                target.gprs.as_ptr(),
                core::ptr::from_mut(self).cast::<u64>(),
                15,
            )
        };
        self.rip = target.ip;
        self.rsp = target.sp;
        self.rflags = target.flags | 0x202;
        self.cs = crate::gdt::USER_CODE_SELECTOR;
        self.ss = crate::gdt::USER_DATA_SELECTOR;
    }
}

#[repr(C)]
pub struct PageFaultFrame {
    // #PF inserts its error code between saved GPRs and the hardware frame.
    r15: u64,
    r14: u64,
    r13: u64,
    r12: u64,
    r11: u64,
    r10: u64,
    r9: u64,
    r8: u64,
    rdi: u64,
    rsi: u64,
    rbp: u64,
    rbx: u64,
    rdx: u64,
    rcx: u64,
    rax: u64,
    error: u64,
    rip: u64,
    cs: u64,
    rflags: u64,
    rsp: u64,
    ss: u64,
}

#[derive(Clone, Copy)]
struct SavedReturn {
    rip: u64,
    cs: u64,
    rflags: u64,
    rsp: u64,
    ss: u64,
    pkru: u32,
}

/// IRQ-scoped owner-only state: publishing a partly written frame is impossible.
enum UserReturn {
    Empty,
    Saved(SavedReturn),
}

#[derive(Clone, Copy)]
struct RegisteredHandlers {
    notify_handler: u64,
    fault_handler: u64,
    handler_stack: u64,
}

struct FaultReturn {
    frame: UserReturn,
    address: u64,
    error: u64,
}

impl FaultReturn {
    const fn new() -> Self {
        Self {
            frame: UserReturn::Empty,
            address: 0,
            error: 0,
        }
    }
    fn save(&mut self, address: u64, source: &PageFaultFrame, pkru: u32) -> bool {
        if !matches!(self.frame, UserReturn::Empty) {
            return false;
        }
        self.frame = UserReturn::Saved(SavedReturn {
            rip: source.rip,
            cs: source.cs,
            rflags: source.rflags,
            rsp: source.rsp,
            ss: source.ss,
            pkru,
        });
        self.address = address;
        self.error = source.error;
        true
    }
    fn restore(&mut self, target: &mut InterruptFrame) -> Option<(u64, u64, u32)> {
        let pkru = self.frame.restore(target)?;
        Some((self.address, self.error, pkru))
    }
}

impl UserReturn {
    fn save(&mut self, frame: &InterruptFrame, pkru: u32) -> bool {
        if !matches!(self, Self::Empty) {
            return false;
        }
        *self = Self::Saved(SavedReturn {
            rip: frame.rip,
            cs: frame.cs,
            rflags: frame.rflags,
            rsp: frame.rsp,
            ss: frame.ss,
            pkru,
        });
        true
    }
    fn restore(&mut self, frame: &mut InterruptFrame) -> Option<u32> {
        let Self::Saved(saved) = core::mem::replace(self, Self::Empty) else {
            return None;
        };
        frame.rip = saved.rip;
        frame.cs = saved.cs;
        frame.rflags = saved.rflags;
        frame.rsp = saved.rsp;
        frame.ss = saved.ss;
        Some(saved.pkru)
    }
}

/// State owned by exactly one CPU.  The single object below is only the
/// initialized linker template; execution uses its GS-selected copies.
/// Registration, GS repair and once-only diagnostics have no remote readers.
pub(crate) struct LocalState {
    gs_base: u64,
    exceptions: Option<context::ExceptionRegistration>,
    handlers: Option<RegisteredHandlers>,
    paths: [u64; gflux_r0::abi::PathCounter::COUNT],
    user_return: UserReturn,
    fault_return: FaultReturn,
}

impl LocalState {
    pub(crate) const fn new() -> Self {
        Self {
            gs_base: 0,
            exceptions: None,
            handlers: None,
            paths: [0; gflux_r0::abi::PathCounter::COUNT],
            user_return: UserReturn::Empty,
            fault_return: FaultReturn::new(),
        }
    }
}
crate::percpu::def_percpu! { static LOCAL_STATE: LocalState = LocalState::new(); }
struct R0CpuState {
    tlb: TlbMailbox,
}
impl R0CpuState {
    const fn new() -> Self {
        Self {
            tlb: TlbMailbox {
                request: CacheAligned::new(TlbRequest {
                    generation: AtomicU64::new(0),
                    scope: AtomicPtr::new(core::ptr::null_mut()),
                }),
                ack: CacheAligned::new(AtomicU64::new(0)),
            },
        }
    }
}
crate::percpu::def_percpu! { shared static R0_CPU_STATE: R0CpuState = R0CpuState::new(); }

pub(crate) fn current_slot() -> usize {
    crate::residency::slot()
}
pub(crate) fn select_slot(slot: usize) {
    crate::residency::select(slot);
}
fn current_owner() -> u64 {
    local_state().owner()
}
fn local_registration() -> crate::percpu::LocalGuard<'static, LocalState> {
    if let Some(resident) = crate::residency::current() {
        // SAFETY: selected context is permanently pinned to this worker.
        unsafe { resident.local.access() }
    } else {
        LOCAL_STATE.access()
    }
}

/// BSP publishes binding/startup metadata; CPUs consume it after the
/// existing Release/Acquire handoff. No hot-path writer mutates this group.
pub(crate) struct InstanceCpuBinding {
    r0cpu: AtomicU64,
    lease_owner: AtomicU64,
    r3cpu: AtomicU8,
    linux_entry: AtomicU64,
    linux_info: AtomicU64,
    pub(crate) notify_targets: [AtomicU8; MAX_CPUS],
}

/// Target CPU publishes the notification pointer and readiness; senders read it.
struct NotificationRoute {
    notify: AtomicPtr<SoftUintr>,
    ready: AtomicBool,
}

/// Cold liveness/registration metadata. The hot deadline resides on its own
/// cache line in permanent R3 kernel storage, shared with the sidecar.
struct CpuTimer {
    active: AtomicU64,
    deadline: AtomicPtr<DeadlineTimer>,
}

/// Coordinator-written request and CPU-written acknowledgement are distinct
/// cache lines. Neither shares a line with notification or timer state.
pub(crate) struct TlbRequest {
    pub(crate) generation: AtomicU64,
    scope: AtomicPtr<crate::tlb::Invalidation>,
}

pub(crate) struct TlbMailbox {
    pub(crate) request: CacheAligned<TlbRequest>,
    pub(crate) ack: CacheAligned<AtomicU64>,
}

#[repr(C, align(64))]
pub(crate) struct InstanceCpuState {
    pub(crate) binding: CacheAligned<InstanceCpuBinding>,
    notification: CacheAligned<NotificationRoute>,
    timer: CacheAligned<CpuTimer>,
}

const _: () = assert!(size_of::<CacheAligned<InstanceCpuBinding>>() == 64);
const _: () = assert!(size_of::<CacheAligned<NotificationRoute>>() == 64);
const _: () = assert!(size_of::<CacheAligned<CpuTimer>>() == 64);
const _: () = assert!(size_of::<TlbMailbox>() == 128);
const _: () = assert!(core::mem::offset_of!(InstanceCpuState, binding).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(InstanceCpuState, notification).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(InstanceCpuState, timer).is_multiple_of(64));

impl InstanceCpuState {
    pub(crate) const fn new() -> Self {
        Self {
            binding: CacheAligned::new(InstanceCpuBinding {
                r0cpu: AtomicU64::new(0),
                lease_owner: AtomicU64::new(0),
                r3cpu: AtomicU8::new(UNASSIGNED_R0_CPU),
                linux_entry: AtomicU64::new(0),
                linux_info: AtomicU64::new(0),
                notify_targets: [const { AtomicU8::new(UNASSIGNED_R0_CPU) }; MAX_CPUS],
            }),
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

    pub(crate) fn set_worker(&self, cpu: usize) {
        self.binding.r0cpu.store(cpu as u64, Ordering::Relaxed);
        let pointer = core::ptr::from_ref(&USER_NOTIFICATIONS[cpu]).cast_mut();
        self.notification.notify.store(
            gflux_r0::layout::physical_pointer::<SoftUintr>(gflux_r0::layout::probe_physical(
                pointer as u64,
            )),
            Ordering::Relaxed,
        );
    }
    pub(crate) fn owner(&self) -> u64 {
        self.binding.lease_owner.load(Ordering::Acquire)
    }
    pub(crate) fn id(&self) -> usize {
        self.binding.r0cpu.load(Ordering::Relaxed) as usize
    }

    pub(crate) fn notify(&self) -> &SoftUintr {
        let pointer = self.notification.notify.load(Ordering::Relaxed);
        assert!(!pointer.is_null());
        // Published before AP start or by registration's Release store.
        unsafe { &*pointer }
    }
}

crate::percpu::def_percpu! { shared static PROBE_CPU:InstanceCpuState=InstanceCpuState::new(); }
#[inline(always)]
pub(crate) fn local_state() -> &'static InstanceCpuState {
    crate::residency::current().map_or(PROBE_CPU.current(), |r| &r.state)
}

pub(crate) fn count_owner_path(owner: u64, counter: gflux_r0::abi::PathCounter) {
    if owner == 0 || owner == current_owner() {
        count_path(counter);
    } else if let Some(resident) = crate::instance::resident(owner, local_state().id()) {
        // SAFETY: TLB work runs on the same pinned worker. Its suspended
        // resident has no concurrent local writer; producers touch atomics.
        unsafe { resident.local.access() }.with_mut(|state| {
            let value = &mut state.paths[counter as usize];
            *value = value.wrapping_add(1);
        });
    }
}

pub fn count_path(counter: gflux_r0::abi::PathCounter) {
    let index = counter as usize;
    local_registration().with_mut(|state| {
        state.paths[index] = state.paths[index].wrapping_add(1);
    });
}

fn return_slot_active() -> bool {
    local_registration().with(|state| !matches!(state.user_return, UserReturn::Empty))
}

fn registered_handlers() -> Option<RegisteredHandlers> {
    local_registration().with(|state| state.handlers)
}

fn publish_handlers(notify_handler: u64, fault_handler: u64, handler_stack: u64) {
    local_registration().with_mut(|state| {
        state.handlers = Some(RegisteredHandlers {
            notify_handler,
            fault_handler,
            handler_stack,
        });
    });
    local_state()
        .notification
        .ready
        .store(true, Ordering::Release);
}

fn path_snapshot() -> [u64; gflux_r0::abi::PathCounter::COUNT] {
    local_registration().with(|state| state.paths)
}

/// Remote per-CPU references are restricted to cross-CPU producer and
/// observation paths. All fields touched remotely are atomic.
pub(crate) fn remote_state(cpu: usize) -> &'static InstanceCpuState {
    crate::residency::remote_current(cpu).map_or(unsafe { PROBE_CPU.remote(cpu) }, |r| &r.state)
}
pub(crate) fn endpoint(cpu: usize, owner: u64) -> &'static InstanceCpuState {
    if crate::residency::entries(cpu).is_empty() {
        return unsafe { PROBE_CPU.remote(cpu) };
    }
    &crate::instance::resident(owner, cpu)
        .expect("instance CPU not admitted")
        .state
}
fn r0cpu_state(cpu: usize) -> &'static R0CpuState {
    unsafe { R0_CPU_STATE.remote(cpu) }
}

pub(crate) fn tlb_mailbox(cpu: usize) -> &'static TlbMailbox {
    &r0cpu_state(cpu).tlb
}

unsafe extern "C" {
    static ap_trampoline_start: u8;
    static ap_trampoline_end: u8;
    static ap_boot_cr3: u8;
    static ap_boot_stack: u8;
    static ap_boot_entry: u8;
    static ap_boot_id: u8;
    fn gflux_enter_user(entry: u64, stack: u64, argument: u64) -> !;
    fn gflux_user_idle();
    static delegated_pt_pages: u8;
    static shared_pt_alias_table: u64;
    static __user_text_start: u8;
    static __user_text_end: u8;
}

pub fn bring_up_aps() -> (u8, u8) {
    let lapic = LocalApic::enable();
    crate::println!(
        "[gflux-r0] local APIC mode: {}",
        if lapic.is_x2apic() { "x2apic" } else { "xapic" }
    );
    let bsp_id = lapic.id();
    let area_count = crate::percpu::init_in_place().expect("invalid per-CPU linker layout");
    for id in 0..MAX_CPUS {
        crate::syscall::set_stack_top(id, unsafe { stack_top(id as u8) });
        let probe_notify = core::ptr::from_ref(&USER_NOTIFICATIONS[id]).cast_mut();
        let notify = gflux_r0::layout::physical_pointer::<SoftUintr>(
            gflux_r0::layout::probe_physical(probe_notify as u64),
        );
        let state = unsafe { PROBE_CPU.remote(id) };
        state.binding.r0cpu.store(id as u64, Ordering::Relaxed);
        state.notification.notify.store(notify, Ordering::Relaxed);
        USER_CONTROLS[id]
            .notify_state
            .store(probe_notify as u64, Ordering::Relaxed);
    }
    crate::percpu::init_percpu_reg(usize::from(bsp_id));
    crate::user_gs::initialize();
    crate::tlb::init_cpu();
    assert_eq!(local_state().id(), usize::from(bsp_id));
    // Replace the temporary low bootstrap GDT before retiring its identity
    // mapping. APs install the same high-half GDT/TSS layout on arrival.
    unsafe { crate::gdt::init_cpu(usize::from(bsp_id), stack_top(bsp_id)) };
    crate::syscall::install();
    crate::println!(
        "[gflux-r0] percpu ready: register=gsbase stride={} cpus={}",
        crate::percpu::area_stride(),
        area_count
    );
    ONLINE_MASK.store(1_u64 << bsp_id, Ordering::Release);

    let requested = logical_cpu_count().min(MAX_CPUS as u8);
    if requested <= 1 {
        return (1, bsp_id);
    }

    let tsc_hz = crate::cpu::tsc_hz();
    assert!(tsc_hz != 0, "AP startup needs a calibrated TSC");
    let retry_ticks = (tsc_hz / 1_000_000)
        .saturating_mul(AP_STARTUP_RETRY_US)
        .max(1);
    let online_timeout_ticks = tsc_hz.saturating_mul(AP_ONLINE_TIMEOUT_SECONDS);

    unsafe { install_trampoline() };
    let cr3 = read_cr3();
    let mut online = 1_u8;
    for apic_id in 0..requested {
        if apic_id == bsp_id {
            continue;
        }

        unsafe {
            patch_u64(&ap_boot_cr3, cr3);
            patch_u64(&ap_boot_stack, stack_top(apic_id));
            patch_u64(&ap_boot_entry, gflux_ap_main as *const () as u64);
            patch_u32(&ap_boot_id, u32::from(apic_id));
        }
        compiler_fence(Ordering::Release);
        let bit = 1_u64 << apic_id;
        lapic.send_init(apic_id);
        lapic.send_startup(apic_id, AP_STARTUP_VECTOR);
        let retry_deadline = crate::cpu::tsc().saturating_add(retry_ticks);
        while ONLINE_MASK.load(Ordering::Acquire) & bit == 0 && crate::cpu::tsc() < retry_deadline {
            core::hint::spin_loop();
        }
        if ONLINE_MASK.load(Ordering::Acquire) & bit == 0 {
            lapic.send_startup(apic_id, AP_STARTUP_VECTOR);
        }

        let online_deadline = crate::cpu::tsc().saturating_add(online_timeout_ticks);
        while ONLINE_MASK.load(Ordering::Acquire) & bit == 0 && crate::cpu::tsc() < online_deadline
        {
            core::hint::spin_loop();
        }
        if ONLINE_MASK.load(Ordering::Acquire) & bit != 0 {
            online += 1;
        } else {
            crate::println!("[gflux-r0] AP {} startup timed out", apic_id);
        }
    }

    (online, bsp_id)
}

pub fn online_mask() -> u64 {
    ONLINE_MASK.load(Ordering::Acquire)
}

pub fn bind_notification_lease(lease: R0CpuLease) {
    if lease.r0cpu_mask == 0 {
        return;
    }
    let targets = lease
        .notification_targets::<MAX_CPUS>()
        .expect("invalid notification lease");
    for (logical, &r0cpu) in targets.iter().enumerate() {
        if r0cpu == UNASSIGNED_R0_CPU {
            break;
        }
        let local = endpoint(usize::from(r0cpu), u64::from(lease.owner));
        local
            .binding
            .lease_owner
            .store(u64::from(lease.owner), Ordering::Release);
        local.binding.r3cpu.store(logical as u8, Ordering::Release);
        for (slot, &target) in local.binding.notify_targets.iter().zip(&targets) {
            assert_eq!(slot.load(Ordering::Relaxed), UNASSIGNED_R0_CPU);
            slot.store(target, Ordering::Release);
        }
        USER_CONTROLS[usize::from(r0cpu)]
            .r3cpu
            .store(logical as u64, Ordering::Release);
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_ap_main(expected_id: u32) -> ! {
    let lapic = LocalApic::enable();
    let actual_id = lapic.id();
    if u32::from(actual_id) != expected_id {
        crate::println!(
            "[gflux-r0] AP id mismatch: expected={} actual={}",
            expected_id,
            actual_id
        );
        crate::halt();
    }

    crate::percpu::init_percpu_reg(usize::from(actual_id));
    crate::user_gs::initialize();
    crate::tlb::init_cpu();
    if local_state().id() != usize::from(actual_id) {
        crate::println!("[gflux-r0] cpu{} GS per-CPU mismatch", actual_id);
        crate::halt();
    }

    let kernel_stack = unsafe { stack_top(actual_id) };
    unsafe { crate::gdt::init_cpu(usize::from(actual_id), kernel_stack) };
    crate::syscall::install();
    let mpk_enabled = crate::pkru::enable();
    crate::load_idt();
    let local = local_state();
    let _ = local.notify().enable();
    USER_CONTROLS[usize::from(actual_id)]
        .cpu_id
        .store(u64::from(actual_id), Ordering::Release);
    USER_CONTROLS[usize::from(actual_id)]
        .mpk_enabled
        .store(u64::from(mpk_enabled), Ordering::Release);
    USER_CONTROLS[usize::from(actual_id)]
        .handler_stack
        .store(unsafe { handler_stack_top(actual_id) }, Ordering::Release);
    ONLINE_MASK.fetch_or(1_u64 << actual_id, Ordering::Release);
    crate::println!(
        "[gflux-r0] cpu{} online (GS per-CPU, pinned ring3 idle)",
        actual_id
    );
    unsafe {
        gflux_enter_user(
            gflux_user_idle as *const () as u64,
            user_stack_top(actual_id),
            core::ptr::addr_of!(USER_CONTROLS[usize::from(actual_id)]) as u64,
        )
    }
}

pub fn handle_page_fault(address: u64, frame: *mut PageFaultFrame) {
    let local = local_state();
    let id = local.id();
    let entered_at = rdtsc_begin();
    let frame = unsafe { &mut *frame };
    let interrupted_pkru = match crate::pkru::enter_r0_domain() {
        Ok(pkru) => pkru,
        Err(()) => {
            crate::println!(
                "[gflux-r0] rejected page fault with invalid PKRU on cpu{}",
                id
            );
            crate::halt();
        }
    };
    let fault_index = fault_index(id, address);
    // Only the per-r0cpu test capability may be resolved. A real gflux-r3
    // registration will replace this fixed range with address-space metadata.
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.error & PF_ERROR_CLASS_MASK == PF_USER_READ_NOT_PRESENT
        && fault_index.is_some()
        && local_registration()
            .with_mut(|state| state.fault_return.save(address, frame, interrupted_pkru));
    if !valid {
        crate::println!(
            "[gflux-r0] fatal page fault: cpu={} address={:#x} error={:#x} rip={:#x}",
            id,
            address,
            frame.error,
            frame.rip
        );
        crate::halt();
    }

    let Some(RegisteredHandlers {
        fault_handler,
        handler_stack,
        ..
    }) = registered_handlers()
    else {
        crate::println!("[gflux-r0] cpu{} has no fault handler", id);
        crate::halt();
    };
    let fault_index = fault_index.expect("validated fault index missing");
    lend_page_table(id);

    boot_tests::fault_started(entered_at);
    frame.rdi = address;
    frame.rsi = frame.error;
    frame.rdx = shared_pt_alias(id) + fault_index * PAGE_TABLE_ENTRY_SIZE;
    frame.rcx = delegated_pte(id, fault_index as usize);
    frame.rip = fault_handler;
    frame.rsp = handler_stack;
}

/// Hardware exceptions from Linux are already copied onto the current task's
/// stack before CPL3 is entered. No r0 fault-return slot must survive a sleep.
pub fn handle_exception(vector: u64, address: u64, frame: *mut PageFaultFrame) {
    let local = local_state();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 && frame.cs & 3 == 3 {
        if let Ok(pkru) = crate::pkru::enter_r0_domain()
            && deliver_linux_exception(local, vector, address, frame, pkru)
        {
            return;
        }
        crate::println!(
            "[gflux-r0] rejected Linux exception context: vector={} ip={:#x} sp={:#x}",
            vector,
            frame.rip,
            frame.rsp
        );
        stop_cpu(local, 1);
    }
    if vector == crate::PAGE_FAULT_VECTOR as u64 {
        handle_page_fault(address, frame);
    } else {
        crate::println!(
            "[gflux-r0] fatal exception: cpu={} vector={} error={:#x} ip={:#x}",
            local.id(),
            vector,
            frame.error,
            frame.rip
        );
        crate::halt();
    }
}

fn deliver_linux_exception(
    local: &InstanceCpuState,
    vector: u64,
    address: u64,
    frame: &mut PageFaultFrame,
    pkru: u32,
) -> bool {
    #[cfg(feature = "exception-probe")]
    let probe_start = rdtsc_begin();
    let Some(config) = local_registration().with(|state| state.exceptions) else {
        return false;
    };
    let Some((stack_top, in_kernel)) = crate::exception::read_stack_state(&config) else {
        return false;
    };
    let Some(placement) = config.stack_placement_registered(stack_top, frame.rsp, pkru) else {
        return false;
    };
    #[cfg(feature = "exception-probe")]
    let probe_read = rdtsc_begin();
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    let stack_bottom = placement.call_stack - context::ENTRY_HEADROOM;
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    if !crate::image::user_range(config.handler, 1, false, true)
        || !crate::image::user_range(
            stack_bottom,
            placement.context + size_of::<GuestContext>() as u64 - stack_bottom,
            true,
            false,
        )
    {
        return false;
    }
    #[cfg(feature = "exception-probe")]
    let probe_admit = rdtsc_begin();
    let interrupted_state = local.notify().disable_snapshot();
    let fsbase: u64;
    unsafe { asm!("rdfsbase {}", out(reg) fsbase, options(nomem, nostack, preserves_flags)) };
    let context = GuestContext {
        gprs: [
            frame.r15, frame.r14, frame.r13, frame.r12, frame.r11, frame.r10, frame.r9, frame.r8,
            frame.rdi, frame.rsi, frame.rbp, frame.rbx, frame.rdx, frame.rcx, frame.rax,
        ],
        rip: frame.rip,
        rflags: frame.rflags,
        rsp: frame.rsp,
        fsbase,
        pkru: u64::from(pkru),
        vector,
        address,
        error: frame.error,
        software_flags: if in_kernel { context::IN_KERNEL } else { 0 }
            | if interrupted_state & gflux_r0::abi::NOTIFY_ENABLED != 0 {
                context::SOFT_IRQ_ENABLED
            } else {
                0
            }
            | if vector == 14 && crate::cpu::local_pf_rf_safe() {
                context::LOCAL_PF_RF_SAFE
            } else {
                0
            },
        ..GuestContext::empty()
    };
    #[cfg(feature = "exception-probe")]
    let probe_snapshot = rdtsc_begin();
    if !crate::exception::write_context(placement.context, &context)
        || !unsafe {
            crate::image::copy_to_kernel_buffer(placement.call_stack, &0_u64.to_le_bytes())
        }
    {
        return false;
    }
    #[cfg(feature = "exception-probe")]
    let probe_copy = rdtsc_begin();
    frame.rdi = placement.context;
    frame.rsi = placement.xstate;
    frame.rip = config.handler;
    frame.rsp = placement.call_stack;
    frame.cs = crate::gdt::USER_CODE_SELECTOR;
    frame.ss = crate::gdt::USER_DATA_SELECTOR;
    frame.rflags = context::RFLAGS_FIXED | context::RFLAGS_IF;
    restore_linux_gs();
    count_path(gflux_r0::abi::PathCounter::Exceptions);
    if vector == 14 {
        count_path(gflux_r0::abi::PathCounter::PageFaults);
    }
    #[cfg(feature = "exception-probe")]
    crate::perf::exception::record(
        local.id(),
        vector,
        [
            probe_start,
            probe_read,
            probe_admit,
            probe_snapshot,
            probe_copy,
            crate::perf::clock::rdtsc_end(),
        ],
    );
    // Successful delegation is a normal runtime event. Path counters and
    // optional probes observe it without serial I/O in the fault-return path.
    true
}

/// Do not let an invalid user RSP/NT flag turn the common IRET into a CPL0
/// #SS/#GP. Deliver that return failure as a Linux #GP on its protected stack.
pub fn validate_interrupt_return(frame: *mut InterruptFrame) {
    let frame = unsafe { &mut *frame };
    let local = local_state();
    if frame.cs & 3 != 3
        || local.timer.active.load(Ordering::Acquire) == 0
        || (context::canonical(frame.rip)
            && context::canonical(frame.rsp)
            && frame.rflags & !context::USER_RFLAGS_MASK == 0)
    {
        return;
    }
    let mut fault = PageFaultFrame {
        r15: frame.r15,
        r14: frame.r14,
        r13: frame.r13,
        r12: frame.r12,
        r11: frame.r11,
        r10: frame.r10,
        r9: frame.r9,
        r8: frame.r8,
        rdi: frame.rdi,
        rsi: frame.rsi,
        rbp: frame.rbp,
        rbx: frame.rbx,
        rdx: frame.rdx,
        rcx: frame.rcx,
        rax: frame.rax,
        error: 0,
        rip: frame.rip,
        cs: frame.cs,
        rflags: frame.rflags & context::USER_RFLAGS_MASK,
        rsp: frame.rsp,
        ss: frame.ss,
    };
    if let Ok(pkru) = crate::pkru::enter_r0_domain()
        && deliver_linux_exception(
            local,
            crate::GENERAL_PROTECTION_VECTOR as u64,
            0,
            &mut fault,
            pkru,
        )
    {
        frame.rdi = fault.rdi;
        frame.rsi = fault.rsi;
        frame.rip = fault.rip;
        frame.rsp = fault.rsp;
        frame.rflags = fault.rflags;
        frame.cs = fault.cs;
        frame.ss = fault.ss;
        return;
    }
    stop_cpu(local, 1);
}

const _: () = assert!(
    core::mem::offset_of!(InterruptFrame, rip) == context::GENERAL_REGISTERS * size_of::<u64>()
);
const _: () = assert!(
    core::mem::offset_of!(PageFaultFrame, error) == context::GENERAL_REGISTERS * size_of::<u64>()
);

/// Called with CPL3 authority checked and kernel PKRU open by syscall.rs.
/// Notification state owns mapping validation and registration lifetime.
pub(super) fn register_bootstrap_handlers(
    notify_handler: u64,
    fault_handler: u64,
    handler_stack: u64,
    notify: u64,
) -> i64 {
    let id = local_state().id();
    if id >= MAX_CPUS
        || !user_text_address(notify_handler)
        || !user_text_address(fault_handler)
        || handler_stack != unsafe { handler_stack_top(id as u8) }
        || !handler_stack.is_multiple_of(USER_STACK_ALIGNMENT)
        || notify != 0
    {
        return GATE_INVALID_ARGUMENT;
    }
    publish_handlers(notify_handler, fault_handler, handler_stack);
    GATE_SUCCESS
}

pub(super) fn validate_linux_handlers(handler: u64, stack: u64, notify: u64) -> bool {
    let stack_start = stack.checked_sub(USER_STACK_SIZE as u64);
    crate::image::user_range(handler, 1, false, true)
        && stack.is_multiple_of(USER_STACK_ALIGNMENT)
        && stack_start.is_some_and(|start| {
            crate::image::user_range(start, USER_STACK_SIZE as u64, true, false)
        })
        && notify.is_multiple_of(align_of::<SoftUintr>() as u64)
        && crate::image::user_range(notify, size_of::<SoftUintr>() as u64, true, false)
}

pub(super) fn install_linux_handlers(handler: u64, stack: u64, notify: u64) {
    local_state().notification.notify.store(
        crate::image::permanent_pointer(notify).expect("notification backing missing")
            as *mut SoftUintr,
        Ordering::Release,
    );
    publish_handlers(handler, 0, stack);
}

pub fn handle_mpk_app_ready(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let expected = if crate::pkru::supported() {
        GFLUX_APP_PKRU
    } else {
        GFLUX_KERNEL_PKRU
    };
    let actual = if crate::pkru::supported() {
        crate::pkru::read()
    } else {
        GFLUX_KERNEL_PKRU
    };
    if id >= MAX_CPUS || frame.cs & 3 != 3 || actual != expected {
        crate::println!(
            "[gflux-r0] rejected app MPK ready: cpu={} actual={:#x} expected={:#x}",
            id,
            actual,
            expected
        );
        crate::halt();
    }
    boot_tests::local()
        .mpk_app_ready
        .store(true, Ordering::Release);
}

pub fn handle_sidecar_request(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let pkru = if crate::pkru::supported() {
        crate::pkru::read()
    } else {
        GFLUX_KERNEL_PKRU
    };
    // Startup-only probe of the exact wait-loop used by MM syscalls. Its
    // private once flag is consumed before Linux admission; the shared arm
    // coordinates the test but is not treated as long-lived authority.
    if frame.rdi == CONTROL_TLB_POLL_TEST
        && frame.cs & 3 == 3
        && user_text_address(frame.rip)
        && local.timer.active.load(Ordering::Acquire) == 0
        && pkru == GFLUX_KERNEL_PKRU
        && USER_CONTROLS[id].tlb_probe_arm.load(Ordering::Acquire) != 0
        && !boot_tests::local()
            .tlb_probe_entered
            .load(Ordering::Relaxed)
    {
        // Single owner, IRQs masked: publish the once-only entry without CAS.
        boot_tests::local()
            .tlb_probe_entered
            .store(true, Ordering::Release);
        let flags: u64;
        unsafe { asm!("pushfq; pop {}", out(reg) flags, options(nomem, preserves_flags)) };
        assert_eq!(flags & RFLAGS_INTERRUPT_ENABLE, 0);
        while !boot_tests::local()
            .tlb_probe_release
            .load(Ordering::Acquire)
        {
            poll_tlb_request();
            core::hint::spin_loop();
        }
        return;
    }
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.rdi == u64::from(CONTROL_CPU_READY)
        && frame.rsi <= u64::from(u32::MAX)
        && pkru == GFLUX_KERNEL_PKRU
        && crate::boot_cpus::submit_cpu_ready(id as u8, frame.rsi as u32);
    if !valid {
        crate::println!("[gflux-r0] rejected sidecar request on cpu{}", id);
        crate::halt();
    }
}

pub fn handle_fault_return(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let Some((address, error, interrupted_pkru)) = (id < MAX_CPUS)
        .then(|| {
            LOCAL_STATE
                .access()
                .with_mut(|state| state.fault_return.restore(frame))
        })
        .flatten()
    else {
        crate::println!("[gflux-r0] invalid delegated fault return on cpu{}", id);
        crate::halt();
    };

    // Revalidate r0-owned metadata; never trust gate registers supplied by CPL3.
    if error & PF_ERROR_CLASS_MASK != PF_USER_READ_NOT_PRESENT || fault_index(id, address).is_none()
    {
        crate::println!("[gflux-r0] rejected delegated fault commit on cpu{}", id);
        crate::halt();
    }
    if !validate_and_revoke_lent_pt(id, address) {
        crate::println!("[gflux-r0] rejected lent page-table update on cpu{}", id);
        crate::halt();
    }
    if !crate::pkru::restore_domain(interrupted_pkru) {
        crate::println!("[gflux-r0] rejected fault return PKRU on cpu{}", id);
        crate::halt();
    }
}

pub fn handle_fault_success(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    if id >= MAX_CPUS || frame.cs & 3 != 3 {
        crate::println!("[gflux-r0] invalid fault-success gate on cpu{}", id);
        crate::halt();
    }
    boot_tests::fault_completed();
}

fn validate_and_revoke_lent_pt(id: usize, fault_address: u64) -> bool {
    let Some(index) = fault_index(id, fault_address) else {
        return false;
    };
    let page = unsafe {
        core::ptr::addr_of!(delegated_pt_pages)
            .add(id * PAGE_SIZE)
            .cast::<u64>()
    };
    let pte_flags = delegated_pte_flags();

    // Ring 3 is quiescent in the commit gate, so the page cannot change while
    // this read-only validation snapshot is examined.
    let entries = unsafe { &*page.cast::<[u64; PAGE_TABLE_ENTRIES]>() };
    if !validate_lent_page_table_prefix(
        entries,
        index as usize + 1,
        first_data_frame(id),
        PAGE_SIZE as u64,
        pte_flags,
    ) {
        for (entry_index, actual) in entries.iter().copied().enumerate() {
            let expected = if entry_index <= index as usize {
                delegated_pte(id, entry_index)
            } else {
                0
            };
            if actual != expected {
                crate::println!(
                    "[gflux-r0] lent PT mismatch: cpu={} index={} actual={:#x} expected={:#x}",
                    id,
                    entry_index,
                    actual,
                    expected
                );
                break;
            }
        }
        return false;
    }

    // Revoke the user alias before the new leaf becomes usable. The page table
    // remains reachable by the MMU and through its supervisor identity map.
    let alias_entry = unsafe {
        core::ptr::addr_of!(shared_pt_alias_table)
            .add(id)
            .cast_mut()
    };
    unsafe { core::ptr::write_volatile(alias_entry, 0) };
    let alias = shared_pt_alias(id);
    unsafe {
        asm!("invlpg [{}]", in(reg) alias, options(nostack, preserves_flags));
        asm!("invlpg [{}]", in(reg) fault_address, options(nostack, preserves_flags));
    }
    true
}

fn lend_page_table(id: usize) {
    let page = gflux_r0::layout::kernel_physical(unsafe {
        core::ptr::addr_of!(delegated_pt_pages).add(id * PAGE_SIZE) as u64
    });
    let alias_entry = unsafe {
        core::ptr::addr_of!(shared_pt_alias_table)
            .add(id)
            .cast_mut()
    };
    unsafe { core::ptr::write_volatile(alias_entry, page | DELEGATED_PAGE_FLAGS) };
    let alias = shared_pt_alias(id);
    unsafe { asm!("invlpg [{}]", in(reg) alias, options(nostack, preserves_flags)) };
}

fn fault_address(id: usize) -> u64 {
    DELEGATED_FAULT_BASE + ((id as u64) << HUGE_PAGE_SHIFT)
}

fn fault_index(id: usize, address: u64) -> Option<u64> {
    let offset = address.checked_sub(fault_address(id))?;
    if !offset.is_multiple_of(PAGE_SIZE as u64) {
        return None;
    }
    let index = offset >> PAGE_SHIFT;
    (index < FAULTS_PER_CPU).then_some(index)
}

fn shared_pt_alias(id: usize) -> u64 {
    SHARED_PT_ALIAS_BASE + (id * PAGE_SIZE) as u64
}

fn first_data_frame(id: usize) -> u64 {
    DELEGATED_DATA_FRAME_BASE + id as u64 * DELEGATED_DATA_FRAME_STRIDE
}

fn delegated_pte(id: usize, index: usize) -> u64 {
    (first_data_frame(id) + (index * PAGE_SIZE) as u64) | delegated_pte_flags()
}

fn delegated_pte_flags() -> u64 {
    if crate::pkru::supported() {
        pte_with_key(DELEGATED_PAGE_FLAGS, GFLUX_APP_PKEY)
    } else {
        DELEGATED_PAGE_FLAGS
    }
}

fn user_text_address(address: u64) -> bool {
    let start = core::ptr::addr_of!(__user_text_start) as u64;
    let end = core::ptr::addr_of!(__user_text_end) as u64;
    address >= start && address < end
}

pub fn handle_notify_interrupt(frame: *mut InterruptFrame) {
    #[cfg(feature = "ipi-bench")]
    let direct_entry_tsc = rdtsc_begin();
    #[cfg(feature = "ipi-path-probe")]
    let entry_tsc = rdtsc_begin();
    let lapic = LocalApic::current();
    #[cfg(any(feature = "ipi-bench", feature = "ipi-path-probe"))]
    let local = local_state();
    count_path(gflux_r0::abi::PathCounter::NotifyIpis);
    let frame = unsafe { &mut *frame };
    let interrupted_pkru =
        crate::pkru::enter_r0_domain().expect("invalid PKRU at notification entry");
    #[cfg(feature = "ipi-bench")]
    crate::perf::ipi::mark_r0_entry(local.id(), direct_entry_tsc);
    if crate::instance::active() && syscall_state().owner() == 0 {
        lapic.eoi();
        retire_stopped_cpu();
        crate::halt();
    }
    if begin_linux(frame) {
        lapic.eoi();
        return;
    }
    let interrupted_pkru = crate::elastic::preempt_for_pending(frame, interrupted_pkru);
    #[cfg(feature = "ipi-path-probe")]
    let before_dispatch = rdtsc_begin();
    let entered_handler = dispatch_pending(local_state(), frame, interrupted_pkru);
    #[cfg(feature = "ipi-path-probe")]
    let after_dispatch = rdtsc_begin();
    if !entered_handler {
        assert!(crate::pkru::restore_domain(interrupted_pkru));
    }
    // A return-gate continuation has no hardware interrupt to acknowledge.
    // Only the actual LAPIC entry issues EOI, once, after draining r0 work.
    lapic.eoi();
    #[cfg(feature = "ipi-path-probe")]
    crate::perf::ipi_path::record(
        local.id(),
        entered_handler,
        entry_tsc,
        before_dispatch,
        after_dispatch,
        crate::perf::clock::rdtsc_end(),
    );
}

#[cfg(feature = "ipi-bench")]
pub fn mark_ipi_bench_r0_exit() {
    let local = local_state();
    crate::perf::ipi::mark_r0_exit(local.id(), crate::perf::clock::rdtsc_end());
}

pub(crate) fn has_boot_entry(slot: usize) -> bool {
    crate::residency::get(slot)
        .state
        .binding
        .linux_entry
        .load(Ordering::Acquire)
        != 0
}

/// Start a resident kernel once. Incoming R0 execution is on supervisor
/// mappings shared by both roots; the private boot frame is entered by IRET.
pub(crate) fn begin_linux(frame: &mut InterruptFrame) -> bool {
    let local = local_state();
    let entry = local.binding.linux_entry.swap(0, Ordering::AcqRel);
    if entry == 0 {
        return false;
    }
    assert!(!return_slot_active());
    crate::cpu::enable();
    local.notify().disable();
    local.notification.ready.store(false, Ordering::Release);
    local.timer.active.store(1, Ordering::Release);
    local_registration().with_mut(|state| {
        state.exceptions = None;
        state.handlers = None;
    });
    if crate::instance::active() {
        unsafe {
            crate::tlb::activate_root(
                syscall_state().owner(),
                0,
                crate::instance::kernel_root(),
                0,
            );
        }
    }
    unsafe {
        asm!("wrfsbase {}", in(reg) 0_u64, options(nostack, preserves_flags));
        crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, 0);
    }
    let stack = if crate::instance::active() {
        crate::instance::boot_stack(local.id())
    } else {
        unsafe { user_stack_top(local.id() as u8) }
    };
    *frame = InterruptFrame::boot(
        entry,
        stack,
        local.binding.linux_info.load(Ordering::Acquire),
    );
    crate::println!(
        "[gflux-r0] Linux CPU handoff: r0cpu={} instance={} entry={:#x}",
        local.id(),
        syscall_state().owner(),
        entry
    );
    true
}

pub fn start_linux(owner: u64, entry: u64, info: u64, cpu_mask: u64) {
    assert!(cpu_mask != 0);
    if crate::instance::active() {
        let (flags, _) =
            crate::image::translate_root(crate::instance::root_for(owner).unwrap(), entry)
                .expect("instance entry unmapped");
        assert_eq!(flags & (1 << 63), 0);
    } else {
        assert!(crate::image::user_range(entry, 1, false, true));
    }
    for (logical, r0cpu) in (0..MAX_CPUS)
        .filter(|r0cpu| cpu_mask & (1 << r0cpu) != 0)
        .enumerate()
    {
        let remote = endpoint(r0cpu, owner);
        remote.binding.linux_info.store(
            info + (logical * size_of::<gflux_r0::abi::LinuxBootInfo>()) as u64,
            Ordering::Relaxed,
        );
        remote.binding.linux_entry.store(entry, Ordering::Release);
        if owner_of(r0cpu) == owner {
            LocalApic::current().send_ipi(r0cpu as u8, NOTIFY_VECTOR);
        }
    }
}

/// Borrowed access to published r0cpu metadata, with no duplicate state.
pub(super) struct SyscallState(&'static InstanceCpuState);

impl SyscallState {
    pub(super) fn id(&self) -> usize {
        self.0.id()
    }
    pub(super) fn owner(&self) -> u64 {
        self.0.binding.lease_owner.load(Ordering::Acquire)
    }
    pub(super) fn is_linux(&self) -> bool {
        self.0.timer.active.load(Ordering::Acquire) != 0
    }
    pub(super) fn register_timer(&self, address: u64) -> i64 {
        if !address.is_multiple_of(align_of::<DeadlineTimer>() as u64)
            || !crate::image::user_range(address, size_of::<DeadlineTimer>() as u64, true, false)
        {
            return GATE_INVALID_ARGUMENT;
        }
        // R3 registers permanent per-CPU kernel storage. Rebinding may repeat
        // the same address, but must never retire storage under the sidecar.
        let pointer = crate::image::permanent_pointer(address).expect("timer backing missing")
            as *mut DeadlineTimer;
        match self.0.timer.deadline.compare_exchange(
            core::ptr::null_mut(),
            pointer,
            Ordering::Release,
            Ordering::Relaxed,
        ) {
            Ok(_) => 0,
            Err(old) if old == pointer => 0,
            Err(_) => GATE_INVALID_ARGUMENT,
        }
    }
    pub(super) fn count(&self, counter: gflux_r0::abi::PathCounter) {
        count_path(counter);
    }
    pub(super) fn path_snapshot(&self) -> [u64; gflux_r0::abi::PathCounter::COUNT] {
        path_snapshot()
    }
}

pub(super) fn syscall_state() -> SyscallState {
    SyscallState(local_state())
}

/// Permanently halt the calling R3 CPU; the instance lease and memory stay reserved.
pub(super) fn stop_current_cpu(code: u64) -> ! {
    stop_cpu(local_state(), code)
}

pub(super) fn set_linux_gs_base(base: u64) {
    local_registration().with_mut(|state| state.gs_base = base);
}

pub(crate) fn registered_guest_gs() -> u64 {
    local_registration().with(|state| state.gs_base)
}

/// A suspended endpoint can accumulate timer/IPI/device work without another
/// edge after it resumes. Drain its existing pending state before returning;
/// its original software IRQ mask still controls R3 handler entry.
pub(crate) fn resume_resident_pending(frame: &mut InterruptFrame, pkru: u32) {
    if !dispatch_pending(local_state(), frame, pkru) {
        assert!(crate::pkru::restore_domain(pkru));
    }
}

pub(super) fn install_exceptions(config: context::ExceptionRegistration) {
    local_registration().with_mut(|state| state.exceptions = Some(config));
}

pub(crate) fn stop_resident(code: u64) {
    let local = local_state();
    local.notification.ready.store(false, Ordering::Release);
    local.notify().disable();
    local.timer.active.store(0, Ordering::Release);
    if let Some(timer) = unsafe { local.timer.deadline.load(Ordering::Acquire).as_ref() } {
        timer.arm(crate::cpu::tsc(), 0);
    }
    assert_eq!(
        crate::mm::switch(syscall_state().owner(), local.id() as u8, 0),
        0
    );
    crate::println!(
        "[gflux-r0] resident stopped: r0cpu={} instance={} code={}",
        local.id(),
        syscall_state().owner(),
        code
    );
}

fn stop_cpu(local: &InstanceCpuState, code: u64) -> ! {
    local.timer.active.store(0, Ordering::Release);
    let timer = local.timer.deadline.load(Ordering::Acquire);
    if let Some(timer) = unsafe { timer.as_ref() } {
        timer.arm(crate::cpu::tsc(), 0);
    }
    assert_eq!(
        crate::mm::switch(
            local.binding.lease_owner.load(Ordering::Acquire),
            local.id() as u8,
            0
        ),
        0
    );
    retire_stopped_cpu();
    crate::println!(
        "[gflux-r0] Linux CPU stopped: r0cpu={} code={} online={:#x}",
        local.id(),
        code,
        online_mask()
    );
    crate::halt();
}

pub fn poll_linux_timers(now: u64) {
    let mut targets = 0;
    for instance in crate::instance::all() {
        let mut mask = instance.cpu_mask();
        while mask != 0 {
            let cpu = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            let remote = &instance
                .resident(cpu)
                .expect("timer endpoint missing")
                .state;
            if remote.timer.active.load(Ordering::Acquire) == 0 {
                continue;
            }
            let ptr = remote.timer.deadline.load(Ordering::Acquire);
            if unsafe { ptr.as_ref() }.is_some_and(|timer| timer.poll(now)) {
                assert!(remote.notify().notify(1_u64 << NOTIFY_TIMER));
                targets |= 1_u64 << cpu;
            }
        }
    }
    // Legacy single-image boot has one endpoint per worker.
    if !crate::instance::active() {
        let mut mask = online_mask();
        while mask != 0 {
            let cpu = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            let remote = remote_state(cpu);
            if remote.timer.active.load(Ordering::Acquire) != 0
                && unsafe { remote.timer.deadline.load(Ordering::Acquire).as_ref() }
                    .is_some_and(|t| t.poll(now))
            {
                assert!(remote.notify().notify(1_u64 << NOTIFY_TIMER));
                targets |= 1_u64 << cpu;
            }
        }
    }
    // Every endpoint retains its own software pending bit. One physical
    // interrupt per worker covers the whole publication batch, even when
    // dozens of its resident Linux clocks expire together.
    LocalApic::current().send_ipi_mask(targets, NOTIFY_VECTOR);
}
pub fn post_endpoint_notification(owner: u64, cpu: u8, vector: u8) -> bool {
    if cpu as usize >= MAX_CPUS || owner == 0 {
        return false;
    }
    let remote = if crate::instance::active() {
        let Some(resident) = crate::instance::resident(owner, cpu as usize) else {
            return false;
        };
        &resident.state
    } else {
        remote_state(cpu as usize)
    };
    if remote.timer.active.load(Ordering::Acquire) == 0 {
        return false;
    }
    send_soft_notification_to(&LocalApic::current(), cpu, remote, vector)
}

/// Hardware has already interrupted this queue's worker. Publish and deliver
/// through this entry frame, preserving software-masked pending notifications.
/// Neither the sidecar nor a self-IPI participates in this path.
pub fn handle_local_device_notification(frame: &mut InterruptFrame, owner: u64, vector: u8) {
    let local = endpoint(local_state().id(), owner);
    if local.timer.active.load(Ordering::Acquire) == 0 {
        return;
    }
    let pkru = crate::pkru::enter_r0_domain().expect("invalid PKRU at device IRQ entry");
    assert!(local.notify().notify(1_u64 << vector));
    let pkru = crate::elastic::preempt_for_pending(frame, pkru);
    if syscall_state().owner() != owner || !dispatch_pending(local_state(), frame, pkru) {
        assert!(crate::pkru::restore_domain(pkru));
    }
}

pub(crate) fn endpoint_pending(slot: usize) -> bool {
    let endpoint = &crate::residency::get(slot).state;
    endpoint.timer.active.load(Ordering::Acquire) != 0 && endpoint.notify().pending() != 0
}

pub fn local_pending() -> bool {
    local_state().notify().pending() != 0
}

/// r0 control traffic is independent of r3's software IRQ-enable state.
/// Snapshot the request before invalidation; never acknowledge a newer
/// generation read only after the flush has already completed.
pub fn handle_tlb_interrupt() {
    poll_tlb_request();
    LocalApic::current().eoi();
}

/// A CPU spinning inside a CLI syscall must still retire private r0 TLB work.
/// No r3 handler or shared state is touched, and the later hardware IPI owns EOI.
pub fn poll_tlb_request() {
    let local = r0cpu_state(local_state().id());
    let generation = local.tlb.request.generation.load(Ordering::Acquire);
    if local.tlb.ack.load(Ordering::Acquire) == generation {
        return;
    }
    // No nested consumer may ACK while this CPU is copying the descriptor.
    // Recheck after disabling IRQs, since an intervening IPI may finish it.
    let _irq = crate::irq::IrqSave::new();
    let generation = local.tlb.request.generation.load(Ordering::Acquire);
    if local.tlb.ack.load(Ordering::Acquire) == generation {
        return;
    }
    let pointer = local.tlb.request.scope.load(Ordering::Relaxed);
    // SAFETY: the coordinator publishes an immutable Copy descriptor before
    // the generation's Release store and retains it until every ACK Acquire.
    // Copy it before ACK; completed/late IPIs never dereference stale pointers.
    // Null is the boot-only full-flush request, with no borrowed descriptor.
    let scope = if pointer.is_null() {
        crate::tlb::Invalidation::All { owner: 0 }
    } else {
        unsafe { pointer.read() }
    };
    count_owner_path(scope.owner(), gflux_r0::abi::PathCounter::TlbIpis);
    scope.apply();
    local.tlb.ack.fetch_max(generation, Ordering::Release);
}

pub(crate) fn request_tlb_flush(lapic: &LocalApic, target: u8, generation: u64) {
    let request = &r0cpu_state(usize::from(target)).tlb.request;
    request
        .scope
        .store(core::ptr::null_mut(), Ordering::Relaxed);
    request.generation.store(generation, Ordering::Release);
    lapic.send_ipi(target, TLB_SHOOTDOWN_VECTOR);
}

/// The loader reuses physical probe frames for Linux. Revoke the probe's
/// user aliases and wait for every CPU's TLB before writing those frames.
pub fn synchronize_loader_mappings() {
    synchronize_mappings(online_mask());
}

pub(crate) static TLB_COORDINATOR: CacheAligned<gflux_r0::sync::TargetLock> =
    CacheAligned::new(gflux_r0::sync::TargetLock::new());

/// A permanently halted r0cpu cannot acknowledge future IPIs. Finish any
/// earlier request and remove it from target snapshots under the same lock
/// used by publishers. Its core lease and Linux memory remain reserved.
fn retire_stopped_cpu() {
    let _coordinator = TLB_COORDINATOR.lock_with(poll_tlb_request);
    poll_tlb_request();
    ONLINE_MASK.fetch_and(!(1_u64 << local_state().id()), Ordering::Release);
}

/// Shared kernel fences retain a whole-machine rendezvous. Private-root
/// fences reserve only their target mailboxes in synchronize_tlb().
pub fn synchronize_mappings(mask: u64) {
    synchronize_tlb(
        mask,
        crate::tlb::Invalidation::All {
            owner: current_owner(),
        },
    );
}

pub fn synchronize_tlb(mask: u64, scope: crate::tlb::Invalidation) {
    if mask == 0 {
        return;
    }
    let current = local_state().id();
    // The caller holds the address-space lifetime lock and excludes local
    // IRQs. An exact self-only private snapshot publishes no remote request;
    // the executing CPU cannot retire underneath it. It therefore needs no
    // global publisher lock. Never prune remote bits before this decision:
    // retirement and shared-kernel fences retain the coordinated path below.
    if mask == 1_u64 << current && matches!(scope, crate::tlb::Invalidation::Private { .. }) {
        scope.apply();
        return;
    }
    // Reserve the complete caller snapshot, before pruning offline bits.
    // CPU retirement reserves all bits and can only shrink this snapshot.
    // Reserving through ACK keeps each per-CPU mailbox single-publisher and
    // each stack-owned descriptor live. Disjoint private mms can overlap;
    // shared mappings still exclude every publisher, including inactive tags.
    let reservation = if matches!(scope, crate::tlb::Invalidation::All { .. }) {
        u64::MAX
    } else {
        mask
    };
    let _coordinator = TLB_COORDINATOR.lock_mask_with(reservation, poll_tlb_request);
    // A r0cpu may have retired while this sender waited for its mailboxes.
    let online = online_mask() & mask;
    if online & !(1_u64 << current) == 0 {
        if online & (1_u64 << current) != 0 {
            scope.apply();
        }
        return;
    }
    let mut requested = [0_u64; MAX_CPUS];
    let lapic = LocalApic::current();
    for (id, requested_generation) in requested.iter_mut().enumerate() {
        if id == current || online & (1_u64 << id) == 0 {
            continue;
        }
        let remote = r0cpu_state(id);
        let generation = remote
            .tlb
            .request
            .generation
            .load(Ordering::Acquire)
            .checked_add(1)
            .expect("TLB generation exhausted");
        remote
            .tlb
            .request
            .scope
            .store(core::ptr::from_ref(&scope).cast_mut(), Ordering::Relaxed);
        remote
            .tlb
            .request
            .generation
            .store(generation, Ordering::Release);
        *requested_generation = generation;
    }
    // Publish every generation before sending any IPI. A receiver may also
    // assist by polling; acknowledgements still follow actual invalidation.
    lapic.send_ipi_mask(online & !(1_u64 << current), TLB_SHOOTDOWN_VECTOR);
    // Overlap the sender's invalidation with remote delivery. Only R0-owned
    // storage is touched before this point; no affected R3 mapping is used.
    // Local completion still precedes the return and every reclaim decision.
    if online & (1_u64 << current) != 0 {
        scope.apply();
    }
    for (id, generation) in requested.into_iter().enumerate() {
        if generation == 0 {
            continue;
        }
        while r0cpu_state(id).tlb.ack.load(Ordering::Acquire) != generation {
            poll_tlb_request();
            core::hint::spin_loop();
        }
    }
}

/// Complete an explicit R3 context return while still on the R0 stack.
pub fn resume_notifications(frame: &mut InterruptFrame, pkru: u32, enabled: bool) {
    let local = local_state();
    if enabled {
        let _ = local.notify().enable();
    } else {
        local.notify().disable();
    }
    if !dispatch_pending(local, frame, pkru) {
        assert!(crate::pkru::restore_domain(pkru));
    }
}

/// Synchronous check after r3 enables notifications and observes pending work.
/// It uses the CPU's registered state, never a caller-supplied state pointer,
/// and does not acknowledge the LAPIC because the poll is synchronous.
/// Delivery core: the caller owns authorization, PKRU and the return transport.
/// A true result transfers the saved frame to the handler; it must use IRET.
pub(super) fn poll_notifications(frame: &mut InterruptFrame, pkru: u32) -> bool {
    count_path(gflux_r0::abi::PathCounter::NotifyPolls);
    if registered_handlers().is_none() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return false;
    }
    // A bootstrap handler cannot recursively overwrite its protected slot.
    if return_slot_active() {
        return false;
    }
    dispatch_pending(local_state(), frame, pkru)
}

/// ReturnPoll is authorized by a successfully assisted committed return record,
/// which may describe App PKRU and must preserve all its restored GPRs.
pub(super) fn poll_return_notifications(frame: &mut InterruptFrame) {
    let pkru = crate::pkru::enter_r0_domain().expect("invalid assisted return PKRU");
    if !poll_notifications(frame, pkru) {
        assert!(crate::pkru::restore_domain(pkru));
    }
}

/// Called after the common syscall entry has authorized the caller.
/// The r0cpu lease, registration and pending state own notification delivery.
pub(super) fn send_notification(target_logical: u64, vector: u64) -> i64 {
    if target_logical >= MAX_CPUS as u64 || vector >= u64::BITS as u64 {
        return GATE_INVALID_ARGUMENT;
    }
    let local = local_state();
    let target = local.binding.notify_targets[target_logical as usize].load(Ordering::Acquire);
    if usize::from(target) >= MAX_CPUS || !local.notification.ready.load(Ordering::Acquire) {
        return GATE_PERMISSION_DENIED;
    }
    let remote = endpoint(usize::from(target), syscall_state().owner());
    if !remote.notification.ready.load(Ordering::Acquire) {
        return GATE_PERMISSION_DENIED;
    }
    send_soft_notification_to(&LocalApic::current(), target, remote, vector as u8);
    GATE_SUCCESS
}

pub(crate) fn notification_target(logical: u64) -> Option<u8> {
    if logical >= MAX_CPUS as u64 {
        return None;
    }
    let target = local_state().binding.notify_targets[logical as usize].load(Ordering::Acquire);
    ((target as usize) < MAX_CPUS).then_some(target)
}

fn restore_linux_gs() {
    // Entry has SWAPGS'd to R0. Repair the inactive CPL3 base before R3
    // uses GS, including after an application's segment-selector write.
    let registered = local_registration().with(|state| state.gs_base);
    unsafe {
        if crate::msr::read(crate::msr::IA32_KERNEL_GS_BASE) != registered {
            crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, registered);
        }
    };
}

/// Called with guest interrupts masked and the kernel PKRU domain active.
/// Returns true when the frame now enters a CPL3 notification handler.
///
/// A completion can expose more pending bits without a producer sending an
/// IPI. Drain r0 work here and construct at most one user entry; subsequent
/// Linux re-enables via the shared protocol after detaching the entry frame.
fn dispatch_pending(
    local: &InstanceCpuState,
    frame: &mut InterruptFrame,
    interrupted_pkru: u32,
) -> bool {
    let id = local.id();
    assert!(id < MAX_CPUS);
    let linux = local.timer.active.load(Ordering::Acquire) != 0;
    // A Linux gate with IF clear must retain pending work for its CPL3 return.
    if linux && frame.cs & 3 != 3 {
        return false;
    }
    // The bootstrap probes retain their protected return-slot protocol.
    if return_slot_active() {
        return false;
    }
    while let Some(vector) = local.notify().try_claim() {
        if frame.cs & 3 == 3
            && (linux
                || local_registration()
                    .with_mut(|state| state.user_return.save(frame, interrupted_pkru)))
        {
            #[cfg(feature = "ipi-path-probe")]
            crate::perf::ipi_path::mark_vector(vector);
            let Some(RegisteredHandlers {
                notify_handler,
                handler_stack,
                ..
            }) = registered_handlers()
            else {
                crate::println!("[gflux-r0] cpu{} has no notification handler", id);
                crate::halt();
            };
            let tail = SyntheticUintrFrame {
                uirrv: u64::from(vector),
                rip: frame.rip,
                rflags: frame.rflags,
                rsp: frame.rsp,
            };
            let tail_address = if linux {
                let address =
                    handler_stack - size_of::<gflux_r0::abi::LinuxNotificationFrame>() as u64;
                let extended = gflux_r0::abi::LinuxNotificationFrame {
                    frame: tail,
                    pkru: u64::from(interrupted_pkru),
                    reserved: 0,
                };
                let bytes = unsafe {
                    core::slice::from_raw_parts(
                        core::ptr::addr_of!(extended).cast(),
                        size_of_val(&extended),
                    )
                };
                // Permanent registered IRQ stack, owned by this stopped CPU.
                if !unsafe { crate::image::copy_to_kernel_buffer(address, bytes) } {
                    stop_cpu(local, 1);
                }
                // No saved r0 frame survives the transfer. ENABLED stays
                // clear until Linux has copied GPR/FP state to its task stack.
                // Re-enabling can then admit nesting or schedule another task.
                local.notify().complete(false);
                count_path(gflux_r0::abi::PathCounter::Notifications);
                restore_linux_gs();
                address
            } else {
                // The freestanding probe can be interrupted inside a C helper
                // that uses RBX for its own locals. Pass its control pointer
                // explicitly after the four-word synthetic return frame.
                let address = handler_stack - size_of::<SyntheticUintrFrame>() as u64 - 8;
                unsafe { core::ptr::write_volatile(address as *mut SyntheticUintrFrame, tail) };
                unsafe {
                    core::ptr::write_volatile(
                        (address + size_of::<SyntheticUintrFrame>() as u64) as *mut u64,
                        core::ptr::addr_of!(USER_CONTROLS[id]) as u64,
                    )
                };
                address
            };
            frame.rip = notify_handler;
            frame.rsp = tail_address;
            // The interrupted flags belong to the UINTR tail, not to the
            // handler's execution. In particular TF must not single-step
            // its first instruction, and C entry requires DF clear.
            frame.rflags = context::RFLAGS_FIXED | context::RFLAGS_IF;
            return true;
        } else {
            boot_tests::local()
                .ipi_count
                .fetch_add(1, Ordering::Release);
            if !local.notify().complete(true) {
                return false;
            }
        }
    }
    false
}

/// Every valid post sends an IPI. Software masking only defers R3 handling,
/// never hardware notification; the receiver's local enable drains pending.
pub(crate) fn send_soft_notification(lapic: &LocalApic, target: u8, vector: u8) -> bool {
    let target_index = usize::from(target);
    if target_index >= MAX_CPUS {
        return false;
    }
    send_soft_notification_to(lapic, target, remote_state(target_index), vector)
}

#[inline(always)]
fn send_soft_notification_to(
    lapic: &LocalApic,
    target: u8,
    remote: &InstanceCpuState,
    vector: u8,
) -> bool {
    let Some(mask) = 1_u64.checked_shl(u32::from(vector)) else {
        return false;
    };
    if !remote.notify().notify(mask) {
        return false;
    }
    lapic.send_ipi(target, NOTIFY_VECTOR);
    true
}

pub fn handle_fast_return(frame: *mut InterruptFrame) {
    let local = local_state();
    count_path(gflux_r0::abi::PathCounter::NotifyReturns);
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.timer.active.load(Ordering::Acquire) != 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let interrupted_pkru = if id < MAX_CPUS && frame.cs & 3 == 3 {
        local_registration().with_mut(|state| state.user_return.restore(frame))
    } else {
        None
    };
    let Some(interrupted_pkru) = interrupted_pkru else {
        crate::println!("[gflux-r0] invalid ring3 interrupt return on cpu{}", id);
        crate::halt();
    };
    // Restore the protected interrupted frame before chaining another entry.
    // The new slot must save the original context and its PKRU, not the return
    // gate RIP/stack or the handler's permissive PKRU.
    let pending = local.notify().complete(true);
    let entered_handler = if pending {
        crate::pkru::enter_r0_domain().expect("invalid PKRU at notification return");
        dispatch_pending(local, frame, interrupted_pkru)
    } else {
        false
    };
    if !entered_handler && !crate::pkru::restore_domain(interrupted_pkru) {
        crate::println!("[gflux-r0] rejected notification return PKRU on cpu{}", id);
        crate::halt();
    }
    boot_tests::local()
        .ipi_count
        .fetch_add(1, Ordering::Release);
}

pub(crate) fn logical_cpu_count() -> u8 {
    let max_leaf = core::arch::x86_64::__cpuid(0).eax;
    if max_leaf >= CPUID_TOPOLOGY_LEAF {
        for subleaf in 0..8 {
            let topology = core::arch::x86_64::__cpuid_count(CPUID_TOPOLOGY_LEAF, subleaf);
            let level_type = (topology.ecx >> CPUID_LEVEL_TYPE_SHIFT) & CPUID_LEVEL_TYPE_MASK;
            if level_type == CPUID_CORE_LEVEL_TYPE && topology.ebx != 0 {
                return topology.ebx.min(u32::from(u8::MAX)) as u8;
            }
            if level_type == 0 {
                break;
            }
        }
    }

    let leaf1 = core::arch::x86_64::__cpuid(1);
    ((leaf1.ebx >> CPUID_MAX_LOGICAL_SHIFT) & CPUID_MAX_LOGICAL_MASK).max(1) as u8
}

fn read_cr3() -> u64 {
    let value: u64;
    unsafe { asm!("mov {}, cr3", out(reg) value, options(nomem, nostack, preserves_flags)) };
    value
}

unsafe fn install_trampoline() {
    let source = core::ptr::addr_of!(ap_trampoline_start);
    let end = core::ptr::addr_of!(ap_trampoline_end);
    let length = end as usize - source as usize;
    assert!(length <= PAGE_SIZE);
    unsafe {
        copy_nonoverlapping(
            source,
            gflux_r0::layout::physical_pointer(AP_TRAMPOLINE_PA as u64),
            length,
        )
    };
}

unsafe fn patch_u64(symbol: *const u8, value: u64) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe {
        write_volatile(
            gflux_r0::layout::physical_pointer((AP_TRAMPOLINE_PA + offset) as u64),
            value,
        )
    };
}

unsafe fn patch_u32(symbol: *const u8, value: u32) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe {
        write_volatile(
            gflux_r0::layout::physical_pointer((AP_TRAMPOLINE_PA + offset) as u64),
            value,
        )
    };
}

unsafe fn stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(AP_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * AP_STACK_SIZE) as u64
}

unsafe fn user_stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(USER_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * USER_STACK_SIZE) as u64
}

unsafe fn handler_stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(HANDLER_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * USER_STACK_SIZE) as u64
}

pub fn owner_of(r0cpu: usize) -> u64 {
    remote_state(r0cpu)
        .binding
        .lease_owner
        .load(Ordering::Acquire)
}
pub fn r3cpu_of(r0cpu: usize) -> u64 {
    u64::from(remote_state(r0cpu).binding.r3cpu.load(Ordering::Acquire))
}
/// Discard probe routes once, before any R3 Linux has started. This is boot
/// placement, not an elasticity operation: logical IDs are stable thereafter.
pub fn install_instance_routes(mask: u64, leases: &[R0CpuLease]) {
    let mut remaining = mask;
    while remaining != 0 {
        let cpu = remaining.trailing_zeros() as usize;
        remaining &= remaining - 1;
        USER_CONTROLS[cpu].r3cpu.store(u64::MAX, Ordering::Release);
        unsafe { PROBE_CPU.remote(cpu) }
            .binding
            .lease_owner
            .store(0, Ordering::Release);
    }
    for &lease in leases {
        bind_notification_lease(lease);
    }
}

/// Park workers omitted from the deployment.
pub fn park_unused(mask: u64) {
    LocalApic::current().send_ipi_mask(mask, NOTIFY_VECTOR);
}
