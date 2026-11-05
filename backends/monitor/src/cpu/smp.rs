use crate::entry::frame::{InterruptFrame, PageFaultFrame};
use crate::instance::cpu::Endpoint;
use crate::instance::registration::{LocalState, RegisteredHandlers, UserReturn};
use crate::mm::shootdown::poll_tlb_request;
use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicU64, Ordering, compiler_fence};

use crate::abi::NOTIFY_VECTOR;
use crate::abi::context::{self, GuestContext};
use crate::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS};
use crate::boot::cpu_assignment::{CpuAssignment, UNASSIGNED_R0_CPU};
use crate::boot::mailbox::CONTROL_CPU_READY;
use crate::cpu::mpk::{GFLUX_APP_PKEY, GFLUX_APP_PKRU, GFLUX_KERNEL_PKRU, pte_with_key};
use crate::cpu::notify::SoftUintr;
use crate::mm::paging::{PAGE_TABLE_ENTRIES, validate_lent_page_table_prefix};

use crate::boot::tests::{self, FAULTS_PER_CPU, USER_CONTROLS, USER_NOTIFICATIONS};

use crate::MAX_CPUS;
use crate::cpu::lapic::LocalApic;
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
pub(crate) fn current_slot() -> usize {
    crate::sched::slot()
}

pub(crate) fn current_owner() -> u64 {
    local_state().owner()
}

pub(crate) fn local_registration() -> crate::cpu::percpu::LocalGuard<'static, LocalState> {
    if let Some(resident) = crate::sched::current() {
        // SAFETY: selected context is permanently pinned to this worker.
        resident.local()
    } else {
        crate::sched::boot_local()
    }
}

#[inline(always)]
pub(crate) fn local_state() -> &'static Endpoint {
    crate::sched::current().map_or(crate::sched::boot_endpoint(), |r| &r.state)
}

pub(crate) fn count_owner_path(owner: u64, counter: crate::abi::PathCounter) {
    if owner == 0 || owner == current_owner() {
        count_path(counter);
    } else if let Some(resident) = crate::instance::cpu(owner, local_state().id()) {
        // SAFETY: TLB work runs on the same pinned worker. Its suspended
        // resident has no concurrent local writer; producers touch atomics.
        resident.local().with_mut(|state| {
            let value = &mut state.paths[counter as usize];
            *value = value.wrapping_add(1);
        });
    }
}

pub fn count_path(counter: crate::abi::PathCounter) {
    let index = counter as usize;
    local_registration().with_mut(|state| {
        state.paths[index] = state.paths[index].wrapping_add(1);
    });
}

pub(crate) fn return_slot_active() -> bool {
    local_registration().with(|state| !matches!(state.user_return, UserReturn::Empty))
}

pub(crate) fn registered_handlers() -> Option<RegisteredHandlers> {
    local_registration().with(|state| state.handlers)
}

pub(crate) fn publish_handlers(notify_handler: u64, fault_handler: u64, handler_stack: u64) {
    local_registration().with_mut(|state| {
        state.handlers = Some(RegisteredHandlers {
            notify_handler,
            fault_handler,
            handler_stack,
        });
    });
    local_state().set_ready(true);
}

pub(crate) fn path_snapshot() -> [u64; crate::abi::PathCounter::COUNT] {
    local_registration().with(|state| state.paths)
}

/// Remote per-CPU references are restricted to cross-CPU producer and
/// observation paths. All fields touched remotely are atomic.
pub(crate) fn remote_state(cpu: usize) -> &'static Endpoint {
    crate::sched::remote_current(cpu).map_or(crate::sched::remote_boot_endpoint(cpu), |r| &r.state)
}

pub(crate) fn endpoint(cpu: usize, owner: u64) -> &'static Endpoint {
    if crate::sched::entries(cpu).is_empty() {
        return crate::sched::remote_boot_endpoint(cpu);
    }
    &crate::instance::cpu(owner, cpu)
        .expect("instance CPU not admitted")
        .state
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
        "[gflux-monitor] local APIC mode: {}",
        if lapic.is_x2apic() { "x2apic" } else { "xapic" }
    );
    let bsp_id = lapic.id();
    let area_count = crate::cpu::percpu::init_in_place().expect("invalid per-CPU linker layout");
    for id in 0..MAX_CPUS {
        crate::entry::syscall::set_stack_top(id, unsafe { stack_top(id as u8) });
        let probe_notify = core::ptr::from_ref(&USER_NOTIFICATIONS[id]).cast_mut();
        let state = crate::sched::remote_boot_endpoint(id);
        state.set_worker(id);
        USER_CONTROLS[id]
            .notify_state
            .store(probe_notify as u64, Ordering::Relaxed);
    }
    crate::cpu::percpu::init_percpu_reg(usize::from(bsp_id));
    crate::cpu::user_gs::initialize();
    crate::mm::tlb::init_cpu();
    assert_eq!(local_state().id(), usize::from(bsp_id));
    // Replace the temporary low bootstrap GDT before retiring its identity
    // mapping. APs install the same high-half GDT/TSS layout on arrival.
    unsafe { crate::cpu::gdt::init_cpu(usize::from(bsp_id), stack_top(bsp_id)) };
    crate::entry::syscall::install();
    crate::println!(
        "[gflux-monitor] percpu ready: register=gsbase stride={} cpus={}",
        crate::cpu::percpu::area_stride(),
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
            crate::println!("[gflux-monitor] AP {} startup timed out", apic_id);
        }
    }

    (online, bsp_id)
}

pub fn online_mask() -> u64 {
    ONLINE_MASK.load(Ordering::Acquire)
}

pub fn bind_notification_assignment(assignment: CpuAssignment) {
    if assignment.r0cpu_mask == 0 {
        return;
    }
    let targets = assignment
        .notification_targets::<MAX_CPUS>()
        .expect("invalid notification assignment");
    for (logical, &r0cpu) in targets.iter().enumerate() {
        if r0cpu == UNASSIGNED_R0_CPU {
            break;
        }
        let local = endpoint(usize::from(r0cpu), u64::from(assignment.owner));
        local.bind(assignment, logical as u8);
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
            "[gflux-monitor] AP id mismatch: expected={} actual={}",
            expected_id,
            actual_id
        );
        crate::halt();
    }

    crate::cpu::percpu::init_percpu_reg(usize::from(actual_id));
    crate::cpu::user_gs::initialize();
    crate::mm::tlb::init_cpu();
    if local_state().id() != usize::from(actual_id) {
        crate::println!("[gflux-monitor] cpu{} GS per-CPU mismatch", actual_id);
        crate::halt();
    }

    let kernel_stack = unsafe { stack_top(actual_id) };
    unsafe { crate::cpu::gdt::init_cpu(usize::from(actual_id), kernel_stack) };
    crate::entry::syscall::install();
    let mpk_enabled = crate::cpu::pkru::enable();
    crate::cpu::idt::load_idt();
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
        "[gflux-monitor] cpu{} online (GS per-CPU, pinned ring3 idle)",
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
    let interrupted_pkru = match crate::cpu::pkru::enter_r0_domain() {
        Ok(pkru) => pkru,
        Err(()) => {
            crate::println!(
                "[gflux-monitor] rejected page fault with invalid PKRU on cpu{}",
                id
            );
            crate::halt();
        }
    };
    let fault_index = fault_index(id, address);
    // Only the per-r0cpu test capability may be resolved. A real linux
    // registration will replace this fixed range with address-space metadata.
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.error & PF_ERROR_CLASS_MASK == PF_USER_READ_NOT_PRESENT
        && fault_index.is_some()
        && local_registration()
            .with_mut(|state| state.fault_return.save(address, frame, interrupted_pkru));
    if !valid {
        crate::println!(
            "[gflux-monitor] fatal page fault: cpu={} address={:#x} error={:#x} rip={:#x}",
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
        crate::println!("[gflux-monitor] cpu{} has no fault handler", id);
        crate::halt();
    };
    let fault_index = fault_index.expect("validated fault index missing");
    lend_page_table(id);

    tests::fault_started(entered_at);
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
    if vector == super::idt::PAGE_FAULT_VECTOR as u64
        && local.active()
        && let Ok(pkru) = crate::cpu::pkru::enter_r0_domain()
    {
        let resolved = crate::instance::image::pages::resolve_fault(address, frame.error, pkru);
        assert!(crate::cpu::pkru::restore_domain(pkru));
        if resolved {
            return;
        }
    }
    if local.active() && frame.cs & 3 == 3 {
        if let Ok(pkru) = crate::cpu::pkru::enter_r0_domain()
            && deliver_linux_exception(local, vector, address, frame, pkru)
        {
            return;
        }
        crate::println!(
            "[gflux-monitor] rejected Linux exception context: vector={} ip={:#x} sp={:#x}",
            vector,
            frame.rip,
            frame.rsp
        );
        crate::entry::notify::stop_cpu(local, 1);
    }
    if vector == super::idt::PAGE_FAULT_VECTOR as u64 {
        handle_page_fault(address, frame);
    } else {
        crate::println!(
            "[gflux-monitor] fatal exception: cpu={} vector={} error={:#x} ip={:#x}",
            local.id(),
            vector,
            frame.error,
            frame.rip
        );
        crate::halt();
    }
}

fn deliver_linux_exception(
    local: &Endpoint,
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
    let Some((stack_top, in_kernel)) = crate::entry::exception::read_stack_state(&config) else {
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
    if !crate::mm::image::user_range(config.handler, 1, false, true)
        || !crate::mm::image::user_range(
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
            | if interrupted_state & crate::abi::NOTIFY_ENABLED != 0 {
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
    if !crate::entry::exception::write_context(placement.context, &context)
        || !unsafe {
            crate::mm::image::copy_to_kernel_buffer(placement.call_stack, &0_u64.to_le_bytes())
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
    frame.cs = crate::cpu::gdt::USER_CODE_SELECTOR;
    frame.ss = crate::cpu::gdt::USER_DATA_SELECTOR;
    frame.rflags = context::RFLAGS_FIXED | context::RFLAGS_IF;
    crate::entry::notify::restore_linux_gs();
    count_path(crate::abi::PathCounter::Exceptions);
    if vector == 14 {
        count_path(crate::abi::PathCounter::PageFaults);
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
        || !local.active()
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
    if let Ok(pkru) = crate::cpu::pkru::enter_r0_domain()
        && deliver_linux_exception(
            local,
            super::idt::GENERAL_PROTECTION_VECTOR as u64,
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
    crate::entry::notify::stop_cpu(local, 1);
}

const _: () = assert!(
    core::mem::offset_of!(InterruptFrame, rip) == context::GENERAL_REGISTERS * size_of::<u64>()
);
const _: () = assert!(
    core::mem::offset_of!(PageFaultFrame, error) == context::GENERAL_REGISTERS * size_of::<u64>()
);

/// Called with CPL3 authority checked and kernel PKRU open by syscall.rs.
/// Notification state owns mapping validation and registration lifetime.
pub(crate) fn register_bootstrap_handlers(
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

pub(crate) fn validate_linux_handlers(handler: u64, stack: u64, notify: u64) -> bool {
    let stack_start = stack.checked_sub(USER_STACK_SIZE as u64);
    crate::mm::image::user_range(handler, 1, false, true)
        && stack.is_multiple_of(USER_STACK_ALIGNMENT)
        && stack_start.is_some_and(|start| {
            crate::mm::image::user_range(start, USER_STACK_SIZE as u64, true, false)
        })
        && notify.is_multiple_of(align_of::<SoftUintr>() as u64)
        && crate::mm::image::user_range(notify, size_of::<SoftUintr>() as u64, true, false)
}

pub(crate) fn install_linux_handlers(handler: u64, stack: u64, notify: u64) {
    local_state().set_notify(
        crate::mm::image::permanent_pointer(notify).expect("notification backing missing")
            as *mut SoftUintr,
    );
    publish_handlers(handler, 0, stack);
}

pub fn handle_mpk_app_ready(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let expected = if crate::cpu::pkru::supported() {
        GFLUX_APP_PKRU
    } else {
        GFLUX_KERNEL_PKRU
    };
    let actual = if crate::cpu::pkru::supported() {
        crate::cpu::pkru::read()
    } else {
        GFLUX_KERNEL_PKRU
    };
    if id >= MAX_CPUS || frame.cs & 3 != 3 || actual != expected {
        crate::println!(
            "[gflux-monitor] rejected app MPK ready: cpu={} actual={:#x} expected={:#x}",
            id,
            actual,
            expected
        );
        crate::halt();
    }
    tests::local().mpk_app_ready.store(true, Ordering::Release);
}

pub fn handle_sidecar_request(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let pkru = if crate::cpu::pkru::supported() {
        crate::cpu::pkru::read()
    } else {
        GFLUX_KERNEL_PKRU
    };
    // Startup-only probe of the exact wait-loop used by MM syscalls. Its
    // private once flag is consumed before Linux admission; the shared arm
    // coordinates the test but is not treated as long-lived authority.
    if frame.rdi == CONTROL_TLB_POLL_TEST
        && frame.cs & 3 == 3
        && user_text_address(frame.rip)
        && !local.active()
        && pkru == GFLUX_KERNEL_PKRU
        && USER_CONTROLS[id].tlb_probe_arm.load(Ordering::Acquire) != 0
        && !tests::local().tlb_probe_entered.load(Ordering::Relaxed)
    {
        // Single owner, IRQs masked: publish the once-only entry without CAS.
        tests::local()
            .tlb_probe_entered
            .store(true, Ordering::Release);
        let flags: u64;
        unsafe { asm!("pushfq; pop {}", out(reg) flags, options(nomem, preserves_flags)) };
        assert_eq!(flags & RFLAGS_INTERRUPT_ENABLE, 0);
        while !tests::local().tlb_probe_release.load(Ordering::Acquire) {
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
        && crate::boot::cpus::submit_cpu_ready(id as u8, frame.rsi as u32);
    if !valid {
        crate::println!("[gflux-monitor] rejected sidecar request on cpu{}", id);
        crate::halt();
    }
}

pub fn handle_fault_return(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let Some((address, error, interrupted_pkru)) = (id < MAX_CPUS)
        .then(|| local_registration().with_mut(|state| state.fault_return.restore(frame)))
        .flatten()
    else {
        crate::println!(
            "[gflux-monitor] invalid delegated fault return on cpu{}",
            id
        );
        crate::halt();
    };

    // Revalidate r0-owned metadata; never trust gate registers supplied by CPL3.
    if error & PF_ERROR_CLASS_MASK != PF_USER_READ_NOT_PRESENT || fault_index(id, address).is_none()
    {
        crate::println!(
            "[gflux-monitor] rejected delegated fault commit on cpu{}",
            id
        );
        crate::halt();
    }
    if !validate_and_revoke_lent_pt(id, address) {
        crate::println!(
            "[gflux-monitor] rejected lent page-table update on cpu{}",
            id
        );
        crate::halt();
    }
    if !crate::cpu::pkru::restore_domain(interrupted_pkru) {
        crate::println!("[gflux-monitor] rejected fault return PKRU on cpu{}", id);
        crate::halt();
    }
}

pub fn handle_fault_success(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    if id >= MAX_CPUS || frame.cs & 3 != 3 {
        crate::println!("[gflux-monitor] invalid fault-success gate on cpu{}", id);
        crate::halt();
    }
    tests::fault_completed();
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
                    "[gflux-monitor] lent PT mismatch: cpu={} index={} actual={:#x} expected={:#x}",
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
    let page = crate::mm::layout::kernel_physical(unsafe {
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
    if crate::cpu::pkru::supported() {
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
            crate::mm::layout::physical_pointer(AP_TRAMPOLINE_PA as u64),
            length,
        )
    };
}

unsafe fn patch_u64(symbol: *const u8, value: u64) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe {
        write_volatile(
            crate::mm::layout::physical_pointer((AP_TRAMPOLINE_PA + offset) as u64),
            value,
        )
    };
}

unsafe fn patch_u32(symbol: *const u8, value: u32) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe {
        write_volatile(
            crate::mm::layout::physical_pointer((AP_TRAMPOLINE_PA + offset) as u64),
            value,
        )
    };
}

unsafe fn stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(AP_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * AP_STACK_SIZE) as u64
}

pub(crate) unsafe fn user_stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(USER_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * USER_STACK_SIZE) as u64
}

unsafe fn handler_stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(HANDLER_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * USER_STACK_SIZE) as u64
}

pub fn owner_of(r0cpu: usize) -> u64 {
    remote_state(r0cpu).owner()
}

pub fn r3cpu_of(r0cpu: usize) -> u64 {
    u64::from(remote_state(r0cpu).logical_id())
}

/// Discard probe routes once, before any R3 Linux has started. This is boot
/// placement, not an elasticity operation: logical IDs are stable thereafter.
pub fn install_instance_routes(
    mask: u64,
    assignments: &[CpuAssignment],
    instances: &[crate::instance::Instance],
) {
    let mut remaining = mask;
    while remaining != 0 {
        let cpu = remaining.trailing_zeros() as usize;
        remaining &= remaining - 1;
        USER_CONTROLS[cpu].r3cpu.store(u64::MAX, Ordering::Release);
        crate::sched::remote_boot_endpoint(cpu).retire_probe();
    }
    for (&assignment, instance) in assignments.iter().zip(instances) {
        let targets = assignment.notification_targets::<MAX_CPUS>().unwrap();
        for (logical, &worker) in targets.iter().enumerate() {
            if worker == UNASSIGNED_R0_CPU {
                break;
            }
            let local = &instance.cpu(worker as usize).unwrap().state;
            assert_eq!(local.owner(), assignment.owner as u64);
            assert_eq!(local.logical_id(), logical as u8);
            USER_CONTROLS[worker as usize]
                .r3cpu
                .store(logical as u64, Ordering::Release);
        }
    }
}

/// Park workers omitted from the deployment.
pub fn park_unused(mask: u64) {
    LocalApic::current().send_ipi_mask(mask, NOTIFY_VECTOR);
}

pub(crate) fn boot_endpoint(worker: usize) -> &'static Endpoint {
    crate::sched::remote_boot_endpoint(worker)
}

pub(crate) fn retire_stopped_cpu() {
    let _coordinator = crate::mm::shootdown::COORDINATOR.lock_with(poll_tlb_request);
    poll_tlb_request();
    ONLINE_MASK.fetch_and(!(1_u64 << local_state().id()), Ordering::Release);
}
