use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicU64, Ordering, compiler_fence};

use gflux_r0::notify::SoftUintr;

use super::lapic::LocalApic;

const AP_TRAMPOLINE_PA: usize = 0x8000;
const AP_STARTUP_VECTOR: u8 = (AP_TRAMPOLINE_PA >> 12) as u8;
const MAX_CPUS: usize = 16;
const AP_STACK_SIZE: usize = 32 * 1024;
const USER_STACK_SIZE: usize = 16 * 1024;
const AP_START_TIMEOUT: usize = 100_000_000;
pub const NOTIFY_VECTOR: u8 = 0xf1;

#[repr(C, align(4096))]
struct ApStacks([u8; MAX_CPUS * AP_STACK_SIZE]);

#[repr(C, align(4096))]
struct UserStacks([u8; MAX_CPUS * USER_STACK_SIZE]);

static mut AP_STACKS: ApStacks = ApStacks([0; MAX_CPUS * AP_STACK_SIZE]);
#[unsafe(link_section = ".user_bss")]
static mut USER_STACKS: UserStacks = UserStacks([0; MAX_CPUS * USER_STACK_SIZE]);
static ONLINE_MASK: AtomicU64 = AtomicU64::new(0);
static IPI_COUNTS: [AtomicU64; MAX_CPUS] = [const { AtomicU64::new(0) }; MAX_CPUS];
static NOTIFY_STATES: [SoftUintr; MAX_CPUS] = [const { SoftUintr::new() }; MAX_CPUS];
static USER_RETURNS: [UserReturn; MAX_CPUS] = [const { UserReturn::new() }; MAX_CPUS];

#[repr(C)]
pub struct InterruptFrame {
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
    rip: u64,
    cs: u64,
    rflags: u64,
    rsp: u64,
    ss: u64,
}

struct UserReturn {
    active: AtomicU64,
    rip: AtomicU64,
    cs: AtomicU64,
    rflags: AtomicU64,
    rsp: AtomicU64,
    ss: AtomicU64,
}

impl UserReturn {
    const fn new() -> Self {
        Self {
            active: AtomicU64::new(0),
            rip: AtomicU64::new(0),
            cs: AtomicU64::new(0),
            rflags: AtomicU64::new(0),
            rsp: AtomicU64::new(0),
            ss: AtomicU64::new(0),
        }
    }

    fn save(&self, frame: &InterruptFrame) -> bool {
        if self
            .active
            .compare_exchange(0, 1, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            return false;
        }
        self.rip.store(frame.rip, Ordering::Relaxed);
        self.cs.store(frame.cs, Ordering::Relaxed);
        self.rflags.store(frame.rflags, Ordering::Relaxed);
        self.rsp.store(frame.rsp, Ordering::Relaxed);
        self.ss.store(frame.ss, Ordering::Relaxed);
        self.active.store(2, Ordering::Release);
        true
    }

    fn restore(&self, frame: &mut InterruptFrame) -> bool {
        if self.active.load(Ordering::Acquire) != 2 {
            return false;
        }
        frame.rip = self.rip.load(Ordering::Relaxed);
        frame.cs = self.cs.load(Ordering::Relaxed);
        frame.rflags = self.rflags.load(Ordering::Relaxed);
        frame.rsp = self.rsp.load(Ordering::Relaxed);
        frame.ss = self.ss.load(Ordering::Relaxed);
        self.active.store(0, Ordering::Release);
        true
    }
}

unsafe extern "C" {
    static ap_trampoline_start: u8;
    static ap_trampoline_end: u8;
    static ap_boot_cr3: u8;
    static ap_boot_stack: u8;
    static ap_boot_entry: u8;
    static ap_boot_id: u8;
    fn gflux_enter_user(entry: u64, stack: u64) -> !;
    fn gflux_user_idle();
    fn gflux_user_notify_handler();
}

pub fn bring_up_aps() -> (u8, u8) {
    let lapic = LocalApic::enable();
    let bsp_id = lapic.id();
    ONLINE_MASK.store(1_u64 << bsp_id, Ordering::Release);

    let requested = logical_cpu_count().min(MAX_CPUS as u8);
    if requested <= 1 {
        return (1, bsp_id);
    }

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
        lapic.start_ap(apic_id, AP_STARTUP_VECTOR);

        let bit = 1_u64 << apic_id;
        let mut remaining = AP_START_TIMEOUT;
        while ONLINE_MASK.load(Ordering::Acquire) & bit == 0 && remaining != 0 {
            core::hint::spin_loop();
            remaining -= 1;
        }
        if ONLINE_MASK.load(Ordering::Acquire) & bit != 0 {
            online += 1;
        } else {
            crate::println!("[gflux-r0] AP {} startup timed out", apic_id);
        }
    }

    (online, bsp_id)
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
        super::halt();
    }

    let kernel_stack = unsafe { stack_top(actual_id) };
    unsafe { super::gdt::init_cpu(usize::from(actual_id), kernel_stack) };
    super::load_idt();
    let _ = NOTIFY_STATES[usize::from(actual_id)].enable();
    ONLINE_MASK.fetch_or(1_u64 << actual_id, Ordering::Release);
    crate::println!("[gflux-r0] cpu{} online (pinned ring3 idle)", actual_id);
    unsafe {
        gflux_enter_user(
            gflux_user_idle as *const () as u64,
            user_stack_top(actual_id),
        )
    }
}

pub fn handle_notify_interrupt(frame: *mut InterruptFrame) {
    let lapic = LocalApic::current();
    let id = usize::from(lapic.id());
    if id < MAX_CPUS && NOTIFY_STATES[id].notify(1) && NOTIFY_STATES[id].try_claim() == Some(0) {
        let frame = unsafe { &mut *frame };
        if frame.cs & 3 == 3 && USER_RETURNS[id].save(frame) {
            frame.rip = gflux_user_notify_handler as *const () as u64;
        } else {
            let _ = NOTIFY_STATES[id].complete(true);
            IPI_COUNTS[id].fetch_add(1, Ordering::Release);
        }
    }
    lapic.eoi();
}

pub fn handle_fast_return(frame: *mut InterruptFrame) {
    let id = usize::from(LocalApic::current().id());
    let frame = unsafe { &mut *frame };
    if id >= MAX_CPUS || frame.cs & 3 != 3 || !USER_RETURNS[id].restore(frame) {
        crate::println!("[gflux-r0] invalid ring3 interrupt return on cpu{}", id);
        super::halt();
    }
    let _ = NOTIFY_STATES[id].complete(true);
    IPI_COUNTS[id].fetch_add(1, Ordering::Release);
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
    let before = IPI_COUNTS[target_index].load(Ordering::Acquire);
    lapic.send_ipi(target, NOTIFY_VECTOR);
    wait_for_count(target_index, before + 1);
    crate::println!("[gflux-r0] ipi self-test passed: target={}", target);
}

pub fn benchmark_ipi(online: u8, bsp_id: u8) {
    const SAMPLES: u64 = 64;
    if online <= 1 {
        return;
    }

    let lapic = LocalApic::current();
    let target = (0..logical_cpu_count().min(MAX_CPUS as u8))
        .find(|id| *id != bsp_id && ONLINE_MASK.load(Ordering::Acquire) & (1_u64 << id) != 0)
        .expect("online AP missing");
    let index = usize::from(target);
    let mut minimum = u64::MAX;
    let mut maximum = 0;
    let mut total = 0_u64;

    for _ in 0..SAMPLES {
        let expected = IPI_COUNTS[index].load(Ordering::Acquire) + 1;
        let start = rdtsc_begin();
        lapic.send_ipi(target, NOTIFY_VECTOR);
        wait_for_count(index, expected);
        let elapsed = rdtsc_end() - start;
        minimum = minimum.min(elapsed);
        maximum = maximum.max(elapsed);
        total += elapsed;
    }

    crate::println!(
        "[gflux-r0] ipi latency: samples={} min={} mean={} max={} cycles",
        SAMPLES,
        minimum,
        total / SAMPLES,
        maximum
    );
}

fn wait_for_count(index: usize, expected: u64) {
    let mut remaining = AP_START_TIMEOUT;
    while IPI_COUNTS[index].load(Ordering::Acquire) < expected && remaining != 0 {
        core::hint::spin_loop();
        remaining -= 1;
    }
    assert!(IPI_COUNTS[index].load(Ordering::Acquire) >= expected);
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
    if max_leaf >= 0x0b {
        for subleaf in 0..8 {
            let topology = core::arch::x86_64::__cpuid_count(0x0b, subleaf);
            let level_type = (topology.ecx >> 8) & 0xff;
            if level_type == 2 && topology.ebx != 0 {
                return topology.ebx.min(u32::from(u8::MAX)) as u8;
            }
            if level_type == 0 {
                break;
            }
        }
    }

    let leaf1 = core::arch::x86_64::__cpuid(1);
    ((leaf1.ebx >> 16) & 0xff).max(1) as u8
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
    assert!(length <= 4096);
    unsafe { copy_nonoverlapping(source, AP_TRAMPOLINE_PA as *mut u8, length) };
}

unsafe fn patch_u64(symbol: *const u8, value: u64) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe { write_volatile((AP_TRAMPOLINE_PA + offset) as *mut u64, value) };
}

unsafe fn patch_u32(symbol: *const u8, value: u32) {
    let offset = symbol as usize - core::ptr::addr_of!(ap_trampoline_start) as usize;
    unsafe { write_volatile((AP_TRAMPOLINE_PA + offset) as *mut u32, value) };
}

unsafe fn stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(AP_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * AP_STACK_SIZE) as u64
}

unsafe fn user_stack_top(apic_id: u8) -> u64 {
    let base = unsafe { core::ptr::addr_of_mut!(USER_STACKS.0) as *mut u8 as usize };
    (base + (usize::from(apic_id) + 1) * USER_STACK_SIZE) as u64
}
