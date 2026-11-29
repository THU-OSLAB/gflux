//! Bootstrap and per-CPU state for the online host CPUs.
use crate::entry::frame::InterruptFrame;
use crate::instance::cpu::Endpoint;
use crate::instance::registration::{LocalState, RegisteredHandlers, UserReturn};
use crate::mm::shootdown::poll_tlb_request;
use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicU64, Ordering, compiler_fence};

use crate::boot::cpu_assignment::{CpuAssignment, UNASSIGNED_HOST_CPU};
use crate::boot::mailbox::CONTROL_CPU_READY;
use crate::cpu::notify::NotifyState;
use crate::entry::NOTIFY_VECTOR;
use gflux_abi::uos::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS};

use crate::boot::handoff::{USER_CONTROLS, USER_NOTIFICATIONS};

use crate::MAX_CPUS;
use crate::cpu::lapic::LocalApic;

const AP_TRAMPOLINE_PA: usize = 0x8000;
const AP_STARTUP_VECTOR: u8 = (AP_TRAMPOLINE_PA >> 12) as u8;
const AP_STACK_SIZE: usize = 32 * 1024;
const USER_STACK_SIZE: usize = 16 * 1024;
const AP_STARTUP_RETRY_US: u64 = 20;
const AP_ONLINE_TIMEOUT_SECONDS: u64 = 5;
const PAGE_SHIFT: u32 = 12;
const PAGE_SIZE: usize = 1 << PAGE_SHIFT;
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

pub(crate) fn local_registration() -> crate::cpu::percpu::LocalGuard<'static, LocalState> {
    if let Some(resident) = crate::sched::current() {
        // SAFETY: selected context is permanently pinned to this VM CPU.
        resident.local()
    } else {
        crate::sched::boot_local()
    }
}

#[inline(always)]
pub(crate) fn local_state() -> &'static Endpoint {
    crate::sched::current().map_or(crate::sched::boot_endpoint(), |r| &r.state)
}

pub(crate) fn return_slot_active() -> bool {
    local_registration().with(|state| !matches!(state.user_return, UserReturn::Empty))
}

pub(crate) fn registered_handlers() -> Option<RegisteredHandlers> {
    local_registration().with(|state| state.handlers)
}

fn publish_handlers(notify_handler: u64, handler_stack: u64) {
    local_registration().with_mut(|state| {
        state.handlers = Some(RegisteredHandlers {
            notify_handler,
            handler_stack,
        });
    });
    local_state().set_ready(true);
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
    static __user_text_start: u8;
    static __user_text_end: u8;
}

pub fn bring_up_aps() -> (u8, u8) {
    let lapic = LocalApic::enable();
    crate::println!(
        "[gflux-uos] local APIC mode: {}",
        if lapic.is_x2apic() { "x2apic" } else { "xapic" }
    );
    let bsp_id = lapic.id();
    let area_count = crate::cpu::percpu::init_in_place().expect("invalid per-CPU linker layout");
    for id in 0..MAX_CPUS {
        crate::entry::syscall::set_stack_top(id, unsafe { stack_top(id as u8) });
        let notify = core::ptr::from_ref(&USER_NOTIFICATIONS[id]).cast_mut();
        let state = crate::sched::remote_boot_endpoint(id);
        state.bind_vm_cpu(id);
        USER_CONTROLS[id]
            .notify_state
            .store(notify as u64, Ordering::Relaxed);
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
        "[gflux-uos] percpu ready: register=gsbase stride={} cpus={}",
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
            crate::println!("[gflux-uos] AP {} startup timed out", apic_id);
        }
    }

    (online, bsp_id)
}

pub fn online_mask() -> u64 {
    ONLINE_MASK.load(Ordering::Acquire)
}

pub fn bind_notification_assignment(assignment: CpuAssignment) {
    if assignment.host_cpu_mask == 0 {
        return;
    }
    let targets = assignment
        .notification_targets::<MAX_CPUS>()
        .expect("invalid notification assignment");
    for (logical, &host_cpu) in targets.iter().enumerate() {
        if host_cpu == UNASSIGNED_HOST_CPU {
            break;
        }
        let local = endpoint(usize::from(host_cpu), u64::from(assignment.owner));
        local.bind(assignment, logical as u8);
        USER_CONTROLS[usize::from(host_cpu)]
            .guest_cpu
            .store(logical as u64, Ordering::Release);
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_ap_main(expected_id: u32) -> ! {
    let lapic = LocalApic::enable();
    let actual_id = lapic.id();
    if u32::from(actual_id) != expected_id {
        crate::println!(
            "[gflux-uos] AP id mismatch: expected={} actual={}",
            expected_id,
            actual_id
        );
        crate::halt();
    }

    crate::cpu::percpu::init_percpu_reg(usize::from(actual_id));
    crate::cpu::user_gs::initialize();
    crate::mm::tlb::init_cpu();
    if local_state().id() != usize::from(actual_id) {
        crate::println!("[gflux-uos] cpu{} GS per-CPU mismatch", actual_id);
        crate::halt();
    }

    let kernel_stack = unsafe { stack_top(actual_id) };
    unsafe { crate::cpu::gdt::init_cpu(usize::from(actual_id), kernel_stack) };
    crate::entry::syscall::install();
    crate::cpu::idt::load_idt();
    let local = local_state();
    let _ = local.notify().enable();
    USER_CONTROLS[usize::from(actual_id)]
        .handler_stack
        .store(unsafe { handler_stack_top(actual_id) }, Ordering::Release);
    ONLINE_MASK.fetch_or(1_u64 << actual_id, Ordering::Release);
    crate::println!(
        "[gflux-uos] cpu{} online (GS per-CPU, pinned ring3 idle)",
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

pub(crate) fn register_parked_handler(notify_handler: u64, handler_stack: u64) -> i64 {
    let id = local_state().id();
    if id >= MAX_CPUS
        || !user_text_address(notify_handler)
        || handler_stack != unsafe { handler_stack_top(id as u8) }
        || !handler_stack.is_multiple_of(USER_STACK_ALIGNMENT)
    {
        return GATE_INVALID_ARGUMENT;
    }
    publish_handlers(notify_handler, handler_stack);
    GATE_SUCCESS
}

pub(crate) fn validate_linux_handlers(handler: u64, stack: u64, notify: u64) -> bool {
    let stack_start = stack.checked_sub(USER_STACK_SIZE as u64);
    crate::mm::translation::user_range(handler, 1, false, true)
        && stack.is_multiple_of(USER_STACK_ALIGNMENT)
        && stack_start.is_some_and(|start| {
            crate::mm::translation::user_range(start, USER_STACK_SIZE as u64, true, false)
        })
        && notify.is_multiple_of(align_of::<NotifyState>() as u64)
        && crate::mm::translation::user_range(notify, size_of::<NotifyState>() as u64, true, false)
}

pub(crate) fn install_linux_handlers(handler: u64, stack: u64, notify: u64) {
    local_state().set_notify(
        crate::mm::translation::permanent_pointer(notify).expect("notification backing missing")
            as *mut NotifyState,
    );
    publish_handlers(handler, stack);
}

pub fn handle_sidecar_request(frame: *mut InterruptFrame) {
    let local = local_state();
    let id = local.id();
    let frame = unsafe { &mut *frame };
    if local.active() {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let valid = id < MAX_CPUS
        && frame.cs & 3 == 3
        && frame.rdi == u64::from(CONTROL_CPU_READY)
        && frame.rsi <= u64::from(u32::MAX)
        && crate::boot::cpus::submit_cpu_ready(id as u8, frame.rsi as u32);
    if !valid {
        crate::println!("[gflux-uos] rejected sidecar request on cpu{}", id);
        crate::halt();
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

pub fn owner_of(host_cpu: usize) -> u64 {
    remote_state(host_cpu).owner()
}

pub fn guest_cpu_of(host_cpu: usize) -> u64 {
    u64::from(remote_state(host_cpu).logical_id())
}

/// Discard probe routes once, before any guest Linux has started. This is boot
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
        USER_CONTROLS[cpu]
            .guest_cpu
            .store(u64::MAX, Ordering::Release);
        crate::sched::remote_boot_endpoint(cpu).retire_probe();
    }
    for (&assignment, instance) in assignments.iter().zip(instances) {
        let targets = assignment.notification_targets::<MAX_CPUS>().unwrap();
        for (logical, &vm_cpu) in targets.iter().enumerate() {
            if vm_cpu == UNASSIGNED_HOST_CPU {
                break;
            }
            let local = &instance.cpu(vm_cpu as usize).unwrap().state;
            assert_eq!(local.owner(), assignment.owner as u64);
            assert_eq!(local.logical_id(), logical as u8);
            USER_CONTROLS[vm_cpu as usize]
                .guest_cpu
                .store(logical as u64, Ordering::Release);
        }
    }
}

/// Park VM CPUs omitted from the deployment.
pub fn park_unused(mask: u64) {
    LocalApic::current().send_ipi_mask(mask, NOTIFY_VECTOR);
}

pub(crate) fn retire_stopped_cpu() {
    let _coordinator = crate::mm::shootdown::COORDINATOR.lock_with(poll_tlb_request);
    poll_tlb_request();
    ONLINE_MASK.fetch_and(!(1_u64 << local_state().id()), Ordering::Release);
}
