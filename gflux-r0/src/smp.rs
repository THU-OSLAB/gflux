use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU8, AtomicU64, Ordering, compiler_fence};

use gflux_r0::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS};
use gflux_r0::abi::{NOTIFY_VECTOR, SyntheticUintrFrame};
use gflux_r0::address_space::AddressSpaceTable;
use gflux_r0::context::{self, GuestContext};
use gflux_r0::core_alloc::{CoreLease, UNASSIGNED_VCPU};
use gflux_r0::mailbox::CONTROL_WORKER_READY;
use gflux_r0::mpk::{GFLUX_APP_PKRU, GFLUX_DATA_PKEY, GFLUX_KERNEL_PKRU, pte_with_key};
use gflux_r0::notify::SoftUintr;
use gflux_r0::paging::{PAGE_TABLE_ENTRIES, validate_lent_page_table_prefix};
use gflux_r0::sync::{CacheAligned, OnceValue, SpinLock};
use gflux_r0::timer::DeadlineTimer;

use crate::MAX_CPUS;
use crate::lapic::LocalApic;

const AP_TRAMPOLINE_PA: usize = 0x8000;
const AP_STARTUP_VECTOR: u8 = (AP_TRAMPOLINE_PA >> 12) as u8;
const AP_STACK_SIZE: usize = 32 * 1024;
const USER_STACK_SIZE: usize = 16 * 1024;
const AP_START_TIMEOUT: usize = 100_000_000;
const AP_STARTUP_RETRY_US: u64 = 20;
const AP_ONLINE_TIMEOUT_SECONDS: u64 = 5;
const HUGE_PAGE_SHIFT: u32 = 21;
const PAGE_SHIFT: u32 = 12;
const PAGE_SIZE: usize = 1 << PAGE_SHIFT;
const PAGE_TABLE_ENTRY_SIZE: u64 = size_of::<u64>() as u64;
const FAULTS_PER_WORKER: u64 = 32;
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
const IPI_BENCHMARK_SAMPLES: u64 = 64;
const BENCHMARK_SOFT_VECTOR: u8 = 0;
pub const TLB_SHOOTDOWN_VECTOR: u8 = 0xef;
const PENDING_TEST_SOFT_VECTOR: u8 = 2;
const GFLUX_TIMER_SOFT_VECTOR: u64 = 1;
const TLB_SELF_TEST_OWNER: u64 = 1;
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

/* Boot probe controls are indexed by CPU and remotely polled. Do not place
 * two CPUs' controls on one physical cache line. Assembly field offsets stay
 * unchanged; alignment only pads the element boundary.
 */
#[repr(C, align(64))]
struct UserControl {
    // Offsets are part of the temporary ring-3 assembly ABI in user.S.
    start: AtomicU64,
    cpu_id: AtomicU64,
    mpk_enabled: AtomicU64,
    notify_hold: AtomicU64,
    notify_entered: AtomicU64,
    notify_state: AtomicU64,
    irq_ready: AtomicU64,
    irq_release: AtomicU64,
    irq_result: AtomicU64,
    handler_stack: AtomicU64,
    logical_id: AtomicU64,
    send_target: AtomicU64,
    send_arm: AtomicU64,
    send_result: AtomicU64,
    notify_last_vector: AtomicU64,
    tlb_probe_arm: AtomicU64,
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

static mut AP_STACKS: ApStacks = ApStacks([0; MAX_CPUS * AP_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static mut USER_STACKS: UserStacks = UserStacks([0; MAX_CPUS * USER_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static mut HANDLER_STACKS: UserStacks = UserStacks([0; MAX_CPUS * USER_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static USER_CONTROLS: [UserControl; MAX_CPUS] = [const { UserControl::new() }; MAX_CPUS];
// Shared backing for the pinned test payload; current-CPU lookup is through
// the pointer in GS-selected PerCpuState, not an ID-indexed hot path. A Linux
// loader will bind the corresponding r3 per-CPU gflux_irq_state instead.
#[unsafe(link_section = ".user_bss")]
static USER_NOTIFICATIONS: [SoftUintr; MAX_CPUS] = [const { SoftUintr::new() }; MAX_CPUS];
static ONLINE_MASK: AtomicU64 = AtomicU64::new(0);
// One admitted R3 Linux instance owns the worker lease. Keep its MPK policy
// in R0, not in writable R3 TLS. The unconfigured state filters by default.
#[repr(u8)]
#[derive(Clone, Copy, Eq, PartialEq)]
enum MpkMode {
    Unconfigured,
    Off,
    On,
}
static LINUX_MPK_MODE: AtomicU8 = AtomicU8::new(MpkMode::Unconfigured as u8);

pub(super) fn linux_mpk_filter() -> bool {
    LINUX_MPK_MODE.load(Ordering::Acquire) != MpkMode::Off as u8
}

pub(super) fn configure_linux_mpk(enabled: u64) -> i64 {
    let requested = match enabled {
        0 => MpkMode::Off,
        1 if crate::pkru::supported() => MpkMode::On,
        _ => return GATE_INVALID_ARGUMENT,
    };
    match LINUX_MPK_MODE.compare_exchange(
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
pub struct InterruptFrame {
    // Field order must match the push sequence in GFLUX_INTERRUPT_ENTRY.
    r15: u64,
    r14: u64,
    r13: u64,
    r12: u64,
    r11: u64,
    r10: u64,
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
struct LocalState {
    gs_base: u64,
    exception_logged: bool,
    exceptions: Option<context::ExceptionRegistration>,
    handlers: Option<RegisteredHandlers>,
    paths: [u64; gflux_r0::abi::PathCounter::COUNT],
    user_return: UserReturn,
    fault_return: FaultReturn,
    fault_start: u64,
    fault_stats: BootFaultStats,
    #[cfg(feature = "ipi-path-probe")]
    ipi_path_probe: crate::perf::ipi_path::IpiPathProbe,
    #[cfg(feature = "exception-probe")]
    exception_probe: crate::perf::exception_probe::ExceptionProbe,
}

crate::percpu::def_percpu! {
    static LOCAL_STATE: LocalState = LocalState {
        gs_base: 0,
        exception_logged: false,
        exceptions: None,
        handlers: None,
        paths: [0; gflux_r0::abi::PathCounter::COUNT],
        user_return: UserReturn::Empty,
        fault_return: FaultReturn::new(),
        fault_start: 0,
        fault_stats: BootFaultStats::new(),
        #[cfg(feature = "ipi-path-probe")]
        ipi_path_probe: crate::perf::ipi_path::IpiPathProbe::new(),
        #[cfg(feature = "exception-probe")]
        exception_probe: crate::perf::exception_probe::ExceptionProbe::new(),
    };
}

/// BSP publishes binding/startup metadata; workers consume it after the
/// existing Release/Acquire handoff. No hot-path writer mutates this group.
struct WorkerBinding {
    cpu_id: AtomicU64,
    lease_owner: AtomicU64,
    linux_entry: AtomicU64,
    linux_info: AtomicU64,
    notify_targets: [AtomicU8; MAX_CPUS],
}

/// Target CPU publishes the notification pointer and readiness; senders read it.
struct NotificationRoute {
    notify: AtomicPtr<SoftUintr>,
    ready: AtomicBool,
}

/// Cold liveness/registration metadata. The hot deadline resides on its own
/// cache line in permanent R3 kernel storage, shared with the sidecar.
struct WorkerTimer {
    active: AtomicU64,
    deadline: AtomicPtr<DeadlineTimer>,
}

/// Coordinator-written request and worker-written acknowledgement are distinct
/// cache lines. Neither shares a line with notification or timer state.
struct TlbMailbox {
    request: CacheAligned<AtomicU64>,
    ack: CacheAligned<AtomicU64>,
}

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

struct BootProbeState {
    ipi_entries: CacheAligned<AtomicU64>,
    ipi_count: CacheAligned<AtomicU64>,
    tlb_probe_entered: AtomicBool,
    tlb_probe_release: AtomicBool,
    mpk_app_ready: AtomicBool,
    // The worker publishes once after the entire fault run is complete.
    fault_report: CacheAligned<OnceValue<BootFaultStats>>,
}

#[repr(C, align(64))]
struct PerCpuState {
    binding: CacheAligned<WorkerBinding>,
    notification: CacheAligned<NotificationRoute>,
    timer: CacheAligned<WorkerTimer>,
    tlb: TlbMailbox,
    boot: CacheAligned<BootProbeState>,
}

const _: () = assert!(size_of::<CacheAligned<WorkerBinding>>() == 64);
const _: () = assert!(size_of::<CacheAligned<NotificationRoute>>() == 64);
const _: () = assert!(size_of::<CacheAligned<WorkerTimer>>() == 64);
const _: () = assert!(size_of::<TlbMailbox>() == 128);
const _: () = assert!(core::mem::offset_of!(PerCpuState, binding).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(PerCpuState, notification).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(PerCpuState, timer).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(PerCpuState, tlb).is_multiple_of(64));
const _: () = assert!(core::mem::offset_of!(PerCpuState, boot).is_multiple_of(64));

impl PerCpuState {
    const fn new() -> Self {
        Self {
            binding: CacheAligned::new(WorkerBinding {
                cpu_id: AtomicU64::new(0),
                lease_owner: AtomicU64::new(0),
                linux_entry: AtomicU64::new(0),
                linux_info: AtomicU64::new(0),
                notify_targets: [const { AtomicU8::new(UNASSIGNED_VCPU) }; MAX_CPUS],
            }),
            notification: CacheAligned::new(NotificationRoute {
                notify: AtomicPtr::new(core::ptr::null_mut()),
                ready: AtomicBool::new(false),
            }),
            timer: CacheAligned::new(WorkerTimer {
                active: AtomicU64::new(0),
                deadline: AtomicPtr::new(core::ptr::null_mut()),
            }),
            tlb: TlbMailbox {
                request: CacheAligned::new(AtomicU64::new(0)),
                ack: CacheAligned::new(AtomicU64::new(0)),
            },
            boot: CacheAligned::new(BootProbeState {
                ipi_entries: CacheAligned::new(AtomicU64::new(0)),
                ipi_count: CacheAligned::new(AtomicU64::new(0)),
                tlb_probe_entered: AtomicBool::new(false),
                tlb_probe_release: AtomicBool::new(false),
                mpk_app_ready: AtomicBool::new(false),
                fault_report: CacheAligned::new(OnceValue::new()),
            }),
        }
    }

    fn id(&self) -> usize {
        self.binding.cpu_id.load(Ordering::Relaxed) as usize
    }

    fn notify(&self) -> &SoftUintr {
        let pointer = self.notification.notify.load(Ordering::Relaxed);
        assert!(!pointer.is_null());
        // Published before AP start or by registration's Release store.
        unsafe { &*pointer }
    }
}

crate::percpu::def_percpu! {
    shared static PERCPU_STATE: PerCpuState = PerCpuState::new();
}

#[inline(always)]
fn local_state() -> &'static PerCpuState {
    PERCPU_STATE.current()
}

pub fn count_path(counter: gflux_r0::abi::PathCounter) {
    let index = counter as usize;
    LOCAL_STATE.access().with_mut(|state| {
        state.paths[index] = state.paths[index].wrapping_add(1);
    });
}

fn return_slot_active() -> bool {
    LOCAL_STATE
        .access()
        .with(|state| !matches!(state.user_return, UserReturn::Empty))
}

fn registered_handlers() -> Option<RegisteredHandlers> {
    LOCAL_STATE.access().with(|state| state.handlers)
}

fn publish_handlers(notify_handler: u64, fault_handler: u64, handler_stack: u64) {
    LOCAL_STATE.access().with_mut(|state| {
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
    LOCAL_STATE.access().with(|state| state.paths)
}

/// Remote per-CPU references are restricted to cross-CPU producer and
/// observation paths. All fields touched remotely are atomic.
fn remote_state(cpu: usize) -> &'static PerCpuState {
    unsafe { PERCPU_STATE.remote(cpu) }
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
        remote_state(id)
            .binding
            .cpu_id
            .store(id as u64, Ordering::Relaxed);
        let notify = core::ptr::from_ref(&USER_NOTIFICATIONS[id]).cast_mut();
        remote_state(id)
            .notification
            .notify
            .store(notify, Ordering::Relaxed);
        USER_CONTROLS[id]
            .notify_state
            .store(notify as u64, Ordering::Relaxed);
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

pub fn bind_notification_lease(lease: CoreLease) {
    if lease.cores == 0 {
        return;
    }
    let targets = lease
        .notification_targets::<MAX_CPUS>()
        .expect("invalid notification lease");
    for (logical, &vcpu) in targets.iter().enumerate() {
        if vcpu == UNASSIGNED_VCPU {
            break;
        }
        let local = remote_state(usize::from(vcpu));
        local
            .binding
            .lease_owner
            .store(u64::from(lease.owner), Ordering::Release);
        for (slot, &target) in local.binding.notify_targets.iter().zip(&targets) {
            assert_eq!(slot.load(Ordering::Relaxed), UNASSIGNED_VCPU);
            slot.store(target, Ordering::Release);
        }
        USER_CONTROLS[usize::from(vcpu)]
            .logical_id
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
    // Only the per-vCPU test capability may be resolved. A real gflux-r3
    // registration will replace this fixed range with address-space metadata.
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.error & PF_ERROR_CLASS_MASK == PF_USER_READ_NOT_PRESENT
        && fault_index.is_some()
        && LOCAL_STATE
            .access()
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

    LOCAL_STATE.access().with_mut(|state| {
        state.fault_stats.faults += 1;
        state.fault_start = entered_at;
    });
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
        stop_linux_worker(local, 1);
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
    local: &PerCpuState,
    vector: u64,
    address: u64,
    frame: &mut PageFaultFrame,
    pkru: u32,
) -> bool {
    #[cfg(feature = "exception-probe")]
    let probe_start = rdtsc_begin();
    let Some(config) = LOCAL_STATE.access().with(|state| state.exceptions) else {
        return false;
    };
    let Some((stack_top, in_kernel)) = crate::exception::read_stack_state(&config) else {
        return false;
    };
    let Some(placement) = config.stack_placement(stack_top, frame.rsp) else {
        return false;
    };
    #[cfg(feature = "exception-probe")]
    let probe_read = rdtsc_begin();
    let stack_bottom = placement.call_stack - context::ENTRY_HEADROOM;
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
            },
        ..GuestContext::empty()
    };
    #[cfg(feature = "exception-probe")]
    let probe_snapshot = rdtsc_begin();
    if !crate::exception::write_context(placement.context, &context)
        || !crate::image::copy_to_kernel_buffer(placement.call_stack, &0_u64.to_le_bytes())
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
    LOCAL_STATE.access().with_mut(|state| {
        state.exception_probe.record(
            local.id(),
            vector,
            [
                probe_start,
                probe_read,
                probe_admit,
                probe_snapshot,
                probe_copy,
                rdtsc_end(),
            ],
        )
    });
    if LOCAL_STATE.access().with_mut(|state| {
        let first = !state.exception_logged;
        state.exception_logged = true;
        first
    }) {
        crate::println!(
            "[gflux-r0] Linux exception delegated: vector={} address={:#x} task_owned=true",
            vector,
            address
        );
    }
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
    stop_linux_worker(local, 1);
}

const _: () = assert!(
    core::mem::offset_of!(InterruptFrame, rip) == context::GENERAL_REGISTERS * size_of::<u64>()
);
const _: () = assert!(
    core::mem::offset_of!(PageFaultFrame, error) == context::GENERAL_REGISTERS * size_of::<u64>()
);

pub fn handle_handler_registration(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    let notify_handler = frame.rdi;
    let fault_handler = frame.rsi;
    let handler_stack = frame.rdx;

    if local.timer.active.load(Ordering::Acquire) != 0 {
        let Ok(original_pkru) = crate::pkru::enter_r0_domain() else {
            frame.rax = GATE_PERMISSION_DENIED as u64;
            return;
        };
        if linux_mpk_filter() && original_pkru != GFLUX_KERNEL_PKRU {
            frame.rax = GATE_PERMISSION_DENIED as u64;
            assert!(crate::pkru::restore_domain(original_pkru));
            return;
        }
        let stack_start = handler_stack.checked_sub(USER_STACK_SIZE as u64);
        let valid = frame.cs & 3 == 3
            && crate::image::user_range(notify_handler, 1, false, true)
            && fault_handler == 0
            && handler_stack.is_multiple_of(USER_STACK_ALIGNMENT)
            && stack_start.is_some_and(|start| {
                crate::image::user_range(start, USER_STACK_SIZE as u64, true, false)
            })
            && frame.rcx.is_multiple_of(align_of::<SoftUintr>() as u64)
            && crate::image::user_range(frame.rcx, size_of::<SoftUintr>() as u64, true, false);
        if !valid {
            frame.rax = GATE_INVALID_ARGUMENT as u64;
            assert!(crate::pkru::restore_domain(original_pkru));
            return;
        }
        local
            .notification
            .notify
            .store(frame.rcx as *mut SoftUintr, Ordering::Release);
        publish_handlers(notify_handler, fault_handler, handler_stack);
        frame.rax = 0;
        assert!(crate::pkru::restore_domain(original_pkru));
        return;
    }

    if id >= MAX_CPUS
        || frame.cs & 3 != 3
        || !user_text_address(notify_handler)
        || !user_text_address(fault_handler)
        || handler_stack != unsafe { handler_stack_top(id as u8) }
        || !handler_stack.is_multiple_of(USER_STACK_ALIGNMENT)
    {
        crate::println!("[gflux-r0] rejected handler registration on cpu{}", id);
        crate::halt();
    }
    publish_handlers(notify_handler, fault_handler, handler_stack);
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
    local.boot.mpk_app_ready.store(true, Ordering::Release);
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
        && !local.boot.tlb_probe_entered.load(Ordering::Relaxed)
    {
        // Single owner, IRQs masked: publish the once-only entry without CAS.
        local.boot.tlb_probe_entered.store(true, Ordering::Release);
        let flags: u64;
        unsafe { asm!("pushfq; pop {}", out(reg) flags, options(nomem, preserves_flags)) };
        assert_eq!(flags & RFLAGS_INTERRUPT_ENABLE, 0);
        while !local.boot.tlb_probe_release.load(Ordering::Acquire) {
            poll_tlb_request();
            core::hint::spin_loop();
        }
        return;
    }
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.rdi == u64::from(CONTROL_WORKER_READY)
        && frame.rsi <= u64::from(u32::MAX)
        && pkru == GFLUX_KERNEL_PKRU
        && crate::sidecar::submit_worker_ready(id as u8, frame.rsi as u32);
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
    let now = rdtsc_end();
    let report = LOCAL_STATE.access().with_mut(|state| {
        let elapsed = now - state.fault_start;
        let stats = &mut state.fault_stats;
        stats.minimum = stats.minimum.min(elapsed);
        stats.maximum = stats.maximum.max(elapsed);
        stats.total += elapsed;
        stats.completed += 1;
        (stats.completed == FAULTS_PER_WORKER).then_some(*stats)
    });
    if let Some(report) = report {
        local
            .boot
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
        wait_until(|| remote.boot.fault_report.get().is_some());
        let report = remote.boot.fault_report.get().unwrap();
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
                remote_state(usize::from(id))
                    .boot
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
    (index < FAULTS_PER_WORKER).then_some(index)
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
        pte_with_key(DELEGATED_PAGE_FLAGS, GFLUX_DATA_PKEY)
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
    #[cfg(feature = "direct-ipi-bench")]
    let direct_entry_tsc = rdtsc_begin();
    #[cfg(feature = "ipi-path-probe")]
    let entry_tsc = rdtsc_begin();
    let lapic = LocalApic::current();
    let local = local_state();
    count_path(gflux_r0::abi::PathCounter::NotifyIpis);
    let entries = local.boot.ipi_entries.load(Ordering::Relaxed);
    local
        .boot
        .ipi_entries
        .store(entries.wrapping_add(1), Ordering::Release);
    let frame = unsafe { &mut *frame };
    let interrupted_pkru =
        crate::pkru::enter_r0_domain().expect("invalid PKRU at notification entry");
    #[cfg(feature = "direct-ipi-bench")]
    crate::perf::direct_ipi_bench::mark_r0_entry(local.id(), direct_entry_tsc);
    let entry = local.binding.linux_entry.swap(0, Ordering::AcqRel);
    if entry != 0 {
        assert_eq!(frame.cs & 3, 3);
        assert!(!return_slot_active());
        crate::cpu::enable();
        local.notify().disable();
        local.notification.ready.store(false, Ordering::Release);
        local.timer.active.store(1, Ordering::Release);
        LOCAL_STATE.access().with_mut(|state| {
            state.exceptions = None;
            state.handlers = None;
        });
        frame.rip = entry;
        frame.rsp = unsafe { user_stack_top(local.id() as u8) };
        frame.rdi = local.binding.linux_info.load(Ordering::Acquire);
        frame.rax = 0;
        frame.rflags = 0x202;
        crate::println!(
            "[gflux-r0] Linux worker handoff: vcpu={} entry={:#x}",
            local.id(),
            entry
        );
        lapic.eoi();
        return;
    }
    #[cfg(feature = "ipi-path-probe")]
    let before_dispatch = rdtsc_begin();
    let entered_handler = dispatch_pending(local, frame, interrupted_pkru);
    #[cfg(feature = "ipi-path-probe")]
    let after_dispatch = rdtsc_begin();
    if !entered_handler {
        assert!(crate::pkru::restore_domain(interrupted_pkru));
    }
    // A return-gate continuation has no hardware interrupt to acknowledge.
    // Only the actual LAPIC entry issues EOI, once, after draining r0 work.
    lapic.eoi();
    #[cfg(feature = "ipi-path-probe")]
    LOCAL_STATE.access().with_mut(|state| {
        state.ipi_path_probe.record(
            local.id(),
            entered_handler,
            entry_tsc,
            before_dispatch,
            after_dispatch,
            rdtsc_end(),
        )
    });
}

#[cfg(feature = "direct-ipi-bench")]
pub fn mark_direct_ipi_r0_exit() {
    let local = local_state();
    crate::perf::direct_ipi_bench::mark_r0_exit(local.id(), rdtsc_end());
}

pub fn start_linux(entry: u64, info: u64, worker_mask: u64) {
    assert!(worker_mask != 0 && crate::image::user_range(entry, 1, false, true));
    for (logical, worker) in (0..MAX_CPUS)
        .filter(|worker| worker_mask & (1 << worker) != 0)
        .enumerate()
    {
        let remote = remote_state(worker);
        remote.binding.linux_info.store(
            info + (logical * size_of::<gflux_r0::abi::LinuxBootInfo>()) as u64,
            Ordering::Relaxed,
        );
        remote.binding.linux_entry.store(entry, Ordering::Release);
        LocalApic::current().send_ipi(worker as u8, NOTIFY_VECTOR);
    }
}

/// Borrowed access to published worker metadata, with no duplicate state.
pub(super) struct SyscallState(&'static PerCpuState);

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
        let pointer = address as *mut DeadlineTimer;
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

pub(super) fn stop_current_linux_worker(code: u64) -> ! {
    stop_linux_worker(local_state(), code)
}

pub(super) fn set_linux_gs_base(base: u64) {
    LOCAL_STATE.access().with_mut(|state| state.gs_base = base);
}

pub(super) fn register_exceptions(address: u64) -> i64 {
    match crate::exception::validate_registration(address) {
        Ok(config) => {
            LOCAL_STATE
                .access()
                .with_mut(|state| state.exceptions = Some(config));
            0
        }
        Err(error) => error,
    }
}

fn stop_linux_worker(local: &PerCpuState, code: u64) -> ! {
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
    retire_stopped_worker();
    crate::println!(
        "[gflux-r0] Linux worker stopped: vcpu={} code={} online={:#x}",
        local.id(),
        code,
        online_mask()
    );
    crate::halt();
}

pub fn poll_linux_timers(now: u64) {
    // Snapshot once per scan and visit only live vCPUs. A worker retiring
    // after this snapshot clears linux_active before leaving the online mask.
    let mut online = online_mask();
    while online != 0 {
        let id = online.trailing_zeros() as usize;
        online &= online - 1;
        let remote = remote_state(id);
        if remote.timer.active.load(Ordering::Acquire) == 0 {
            continue;
        }
        let pointer = remote.timer.deadline.load(Ordering::Acquire);
        // Registration publishes permanent, mapped R3 kernel-key storage.
        if unsafe { pointer.as_ref() }.is_some_and(|timer| timer.poll(now)) {
            let _ = send_soft_notification(
                &LocalApic::current(),
                id as u8,
                GFLUX_TIMER_SOFT_VECTOR as u8,
            );
        }
    }
}

pub fn post_linux_notification(target: u8, vector: u8) -> bool {
    if usize::from(target) < MAX_CPUS
        && remote_state(usize::from(target))
            .timer
            .active
            .load(Ordering::Acquire)
            != 0
    {
        send_soft_notification(&LocalApic::current(), target, vector)
    } else {
        false
    }
}

/// r0 control traffic is independent of r3's software IRQ-enable state.
/// Snapshot the request before invalidation; never acknowledge a newer
/// generation read only after the flush has already completed.
pub fn handle_tlb_interrupt() {
    count_path(gflux_r0::abi::PathCounter::TlbIpis);
    poll_tlb_request();
    LocalApic::current().eoi();
}

/// A CPU spinning inside a CLI syscall must still retire private r0 TLB work.
/// No r3 handler or shared state is touched, and the later hardware IPI owns EOI.
pub fn poll_tlb_request() {
    let local = local_state();
    let generation = local.tlb.request.load(Ordering::Acquire);
    if local.tlb.ack.load(Ordering::Acquire) == generation {
        return;
    }
    crate::tlb::flush_all();
    local.tlb.ack.fetch_max(generation, Ordering::Release);
}

fn request_tlb_flush(lapic: &LocalApic, target: u8, generation: u64) {
    remote_state(usize::from(target))
        .tlb
        .request
        .store(generation, Ordering::Release);
    lapic.send_ipi(target, TLB_SHOOTDOWN_VECTOR);
}

/// The loader reuses physical probe frames for Linux. Revoke the probe's
/// user aliases and wait for every CPU's TLB before writing those frames.
pub fn synchronize_loader_mappings() {
    synchronize_mappings(online_mask());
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
            wait_until(|| {
                remote_state(id)
                    .boot
                    .tlb_probe_entered
                    .load(Ordering::Acquire)
            });
        }
    }
    // Every target is now inside a CPL0 interrupt gate with hardware IF=0.
    // This can finish only via polling, not by servicing the pending IPI.
    synchronize_mappings(targets);
    for id in 0..MAX_CPUS {
        if targets & (1_u64 << id) != 0 {
            remote_state(id)
                .boot
                .tlb_probe_release
                .store(true, Ordering::Release);
        }
    }
    crate::println!(
        "[gflux-r0] cooperative TLB shootdown passed: cli_waiters={}",
        targets.count_ones()
    );
}

static TLB_COORDINATOR: CacheAligned<SpinLock<()>> = CacheAligned::new(SpinLock::new(()));

/// A permanently halted worker cannot acknowledge future IPIs. Finish any
/// earlier request and remove it from target snapshots under the same lock
/// used by publishers. Its core lease and Linux memory remain reserved.
fn retire_stopped_worker() {
    let _coordinator = TLB_COORDINATOR.lock_with(poll_tlb_request);
    poll_tlb_request();
    ONLINE_MASK.fetch_and(!(1_u64 << local_state().id()), Ordering::Release);
}

/// Serialize generation publication across all roots, including the shared
/// kernel template. Contending mutators assist incoming shootdowns instead of
/// waiting with hardware interrupts masked and deadlocking one another.
pub fn synchronize_mappings(mask: u64) {
    if mask == 0 {
        return;
    }
    let _coordinator = TLB_COORDINATOR.lock_with(poll_tlb_request);
    // A worker may have retired while this sender waited for the coordinator.
    let online = online_mask() & mask;
    let current = local_state().id();
    let mut requested = [0_u64; MAX_CPUS];
    if online & (1_u64 << current) != 0 {
        crate::tlb::flush_all();
    }
    if online & !(1_u64 << current) == 0 {
        return;
    }
    let lapic = LocalApic::current();
    for (id, requested_generation) in requested.iter_mut().enumerate() {
        if id == current || online & (1_u64 << id) == 0 {
            continue;
        }
        let remote = remote_state(id);
        let generation = remote
            .tlb
            .request
            .load(Ordering::Acquire)
            .checked_add(1)
            .expect("TLB generation exhausted");
        request_tlb_flush(&lapic, id as u8, generation);
        *requested_generation = generation;
    }
    for (id, generation) in requested.into_iter().enumerate() {
        if generation == 0 {
            continue;
        }
        while remote_state(id).tlb.ack.load(Ordering::Acquire) != generation {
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
/// and does not acknowledge the LAPIC because this is a software interrupt.
pub fn handle_notify_poll(frame: *mut InterruptFrame, assisted: bool) {
    let local = local_state();
    count_path(gflux_r0::abi::PathCounter::NotifyPolls);
    let frame = unsafe { &mut *frame };
    let Ok(interrupted_pkru) = crate::pkru::enter_r0_domain() else {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    };
    if frame.cs & 3 != 3
        || (!assisted && linux_mpk_filter() && interrupted_pkru != GFLUX_KERNEL_PKRU)
        || registered_handlers().is_none()
    {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        assert!(crate::pkru::restore_domain(interrupted_pkru));
        return;
    }
    // r0's protected slot is authoritative even if r3 tampers with shared bits.
    if return_slot_active() {
        assert!(crate::pkru::restore_domain(interrupted_pkru));
        return;
    }
    if !dispatch_pending(local, frame, interrupted_pkru) {
        assert!(crate::pkru::restore_domain(interrupted_pkru));
    }
}

/// Called after the common syscall entry has authorized the caller.
/// The worker lease, registration and pending state own notification delivery.
pub(super) fn send_notification(target_logical: u64, vector: u64) -> i64 {
    if target_logical >= MAX_CPUS as u64 || vector >= u64::BITS as u64 {
        return GATE_INVALID_ARGUMENT;
    }
    let local = local_state();
    let target = local.binding.notify_targets[target_logical as usize].load(Ordering::Acquire);
    if usize::from(target) >= MAX_CPUS || !local.notification.ready.load(Ordering::Acquire) {
        return GATE_PERMISSION_DENIED;
    }
    let remote = remote_state(usize::from(target));
    if !remote.notification.ready.load(Ordering::Acquire) {
        return GATE_PERMISSION_DENIED;
    }
    send_soft_notification_to(&LocalApic::current(), target, remote, vector as u8);
    GATE_SUCCESS
}

fn restore_linux_gs() {
    // Entry has SWAPGS'd to R0. Repair the inactive CPL3 base before R3
    // uses GS, including after an application's segment-selector write.
    unsafe {
        crate::msr::write(
            crate::msr::IA32_KERNEL_GS_BASE,
            LOCAL_STATE.access().with(|state| state.gs_base),
        )
    };
}

/// Called with guest interrupts masked and the kernel PKRU domain active.
/// Returns true when the frame now enters a CPL3 notification handler.
///
/// A completion can expose more pending bits without a producer sending an
/// IPI. Drain r0 work here and construct at most one user entry; subsequent
/// Linux re-enables via the shared protocol after detaching the entry frame.
fn dispatch_pending(
    local: &PerCpuState,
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
                || LOCAL_STATE
                    .access()
                    .with_mut(|state| state.user_return.save(frame, interrupted_pkru)))
        {
            #[cfg(feature = "ipi-path-probe")]
            LOCAL_STATE
                .access()
                .with_mut(|state| state.ipi_path_probe.mark_vector(vector));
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
                if !crate::image::copy_to_kernel_buffer(address, bytes) {
                    stop_linux_worker(local, 1);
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
            local.boot.ipi_count.fetch_add(1, Ordering::Release);
            if !local.notify().complete(true) {
                return false;
            }
        }
    }
    false
}

/// Every valid post sends an IPI. Software masking only defers R3 handling,
/// never hardware notification; the receiver's local enable drains pending.
fn send_soft_notification(lapic: &LocalApic, target: u8, vector: u8) -> bool {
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
    remote: &PerCpuState,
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
        LOCAL_STATE
            .access()
            .with_mut(|state| state.user_return.restore(frame))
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
    local.boot.ipi_count.fetch_add(1, Ordering::Release);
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
    let before = remote_state(target_index)
        .boot
        .ipi_count
        .load(Ordering::Acquire);
    assert!(send_soft_notification(
        &lapic,
        target,
        BENCHMARK_SOFT_VECTOR
    ));
    wait_for_count(target_index, before + 1);
    crate::println!("[gflux-r0] ipi self-test passed: target={}", target);
}

pub fn benchmark_ipi(online: u8, bsp_id: u8) {
    if online <= 1 {
        return;
    }

    let lapic = LocalApic::current();
    let target = (0..logical_cpu_count().min(MAX_CPUS as u8))
        .find(|id| *id != bsp_id && ONLINE_MASK.load(Ordering::Acquire) & (1_u64 << id) != 0)
        .expect("online AP missing");
    let index = usize::from(target);
    let mut pending_minimum = u64::MAX;
    let mut pending_maximum = 0;
    let mut pending_total = 0_u64;
    let mut apic_minimum = u64::MAX;
    let mut apic_maximum = 0;
    let mut apic_total = 0_u64;
    let mut send_minimum = u64::MAX;
    let mut send_maximum = 0;
    let mut send_total = 0_u64;
    let mut entry_minimum = u64::MAX;
    let mut entry_maximum = 0;
    let mut entry_total = 0_u64;
    let mut minimum = u64::MAX;
    let mut maximum = 0;
    let mut total = 0_u64;

    for _ in 0..IPI_BENCHMARK_SAMPLES {
        let remote = remote_state(index);
        let expected_entry = remote.boot.ipi_entries.load(Ordering::Acquire) + 1;
        let expected = remote.boot.ipi_count.load(Ordering::Acquire) + 1;
        let start = rdtsc_begin();
        // This is the validated target/vector branch of send_soft_notification.
        // The ordinary helper is exercised immediately above by ipi_self_test.
        assert!(remote.notify().notify(1_u64 << BENCHMARK_SOFT_VECTOR));
        let pending_elapsed = rdtsc_end() - start;
        lapic.send_ipi(target, NOTIFY_VECTOR);
        let send_elapsed = rdtsc_end() - start;
        wait_for_atomic(&remote.boot.ipi_entries, expected_entry);
        // Sender-observed entry: includes remote cache-line visibility and
        // polling, not a one-way receiver-local interrupt timestamp.
        let entry_elapsed = rdtsc_end() - start;
        wait_for_count(index, expected);
        let elapsed = rdtsc_end() - start;
        let apic_elapsed = send_elapsed - pending_elapsed;
        pending_minimum = pending_minimum.min(pending_elapsed);
        pending_maximum = pending_maximum.max(pending_elapsed);
        pending_total += pending_elapsed;
        apic_minimum = apic_minimum.min(apic_elapsed);
        apic_maximum = apic_maximum.max(apic_elapsed);
        apic_total += apic_elapsed;
        send_minimum = send_minimum.min(send_elapsed);
        send_maximum = send_maximum.max(send_elapsed);
        send_total += send_elapsed;
        entry_minimum = entry_minimum.min(entry_elapsed);
        entry_maximum = entry_maximum.max(entry_elapsed);
        entry_total += entry_elapsed;
        minimum = minimum.min(elapsed);
        maximum = maximum.max(elapsed);
        total += elapsed;
    }

    crate::println!(
        "[gflux-r0] ipi pending-post: samples={} min={} mean={} max={} cycles",
        IPI_BENCHMARK_SAMPLES,
        pending_minimum,
        pending_total / IPI_BENCHMARK_SAMPLES,
        pending_maximum
    );
    crate::println!(
        "[gflux-r0] ipi apic-send: samples={} min={} mean={} max={} cycles",
        IPI_BENCHMARK_SAMPLES,
        apic_minimum,
        apic_total / IPI_BENCHMARK_SAMPLES,
        apic_maximum
    );
    crate::println!(
        "[gflux-r0] ipi send-return: samples={} min={} mean={} max={} cycles",
        IPI_BENCHMARK_SAMPLES,
        send_minimum,
        send_total / IPI_BENCHMARK_SAMPLES,
        send_maximum
    );
    crate::println!(
        "[gflux-r0] ipi r0-entry-observed: samples={} min={} mean={} max={} cycles",
        IPI_BENCHMARK_SAMPLES,
        entry_minimum,
        entry_total / IPI_BENCHMARK_SAMPLES,
        entry_maximum
    );
    crate::println!(
        "[gflux-r0] ipi latency: samples={} min={} mean={} max={} cycles",
        IPI_BENCHMARK_SAMPLES,
        minimum,
        total / IPI_BENCHMARK_SAMPLES,
        maximum
    );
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
    let completed = remote.boot.ipi_count.load(Ordering::Acquire);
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
    assert_eq!(remote.boot.ipi_count.load(Ordering::Acquire), completed);
    control.notify_hold.store(0, Ordering::Release);

    wait_for_atomic(&remote.boot.ipi_count, completed + 3);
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
        let completed = remote.boot.ipi_count.load(Ordering::Acquire);
        let generation = remote.tlb.ack.load(Ordering::Acquire) + 1;
        request_tlb_flush(&lapic, id, generation);
        wait_for_atomic(&remote.tlb.ack, generation);
        assert_eq!(remote.notify().state() & gflux_r0::abi::NOTIFY_ENABLED, 0);
        assert_eq!(remote.boot.ipi_count.load(Ordering::Acquire), completed);
        assert!(send_soft_notification(&lapic, id, BENCHMARK_SOFT_VECTOR));
        control.irq_release.store(1, Ordering::Release);
        wait_for_atomic(&control.irq_result, 1);
        assert_eq!(control.irq_result.load(Ordering::Acquire), 1);
        assert_eq!(remote.boot.ipi_count.load(Ordering::Acquire), completed + 1);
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
        let before = remote_state(destination)
            .boot
            .ipi_count
            .load(Ordering::Acquire);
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

#[cfg(feature = "direct-ipi-bench")]
pub fn direct_ipi_benchmark(worker_mask: u64) {
    if worker_mask.count_ones() < 2 {
        crate::perf::direct_ipi_bench::skip();
        return;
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
    crate::perf::direct_ipi_bench::run(sender_logical, receiver_logical, receiver);
}

fn wait_for_count(index: usize, expected: u64) {
    wait_for_atomic(&remote_state(index).boot.ipi_count, expected);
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

fn rdtsc_begin() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "lfence",
            "rdtsc",
            out("eax") low,
            out("edx") high,
            options(nomem, nostack)
        )
    };
    (u64::from(high) << 32) | u64::from(low)
}

fn rdtsc_end() -> u64 {
    let low: u32;
    let high: u32;
    unsafe {
        asm!(
            "rdtscp",
            "lfence",
            out("eax") low,
            out("edx") high,
            out("ecx") _,
            options(nomem, nostack)
        )
    };
    (u64::from(high) << 32) | u64::from(low)
}

fn logical_cpu_count() -> u8 {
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
