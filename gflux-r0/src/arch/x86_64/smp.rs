use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_volatile};
use core::sync::atomic::{AtomicU64, Ordering, compiler_fence};

use super::lapic::LocalApic;

const AP_TRAMPOLINE_PA: usize = 0x8000;
const AP_STARTUP_VECTOR: u8 = (AP_TRAMPOLINE_PA >> 12) as u8;
const MAX_CPUS: usize = 16;
const AP_STACK_SIZE: usize = 32 * 1024;
const AP_START_TIMEOUT: usize = 100_000_000;

#[repr(C, align(4096))]
struct ApStacks([u8; MAX_CPUS * AP_STACK_SIZE]);

static mut AP_STACKS: ApStacks = ApStacks([0; MAX_CPUS * AP_STACK_SIZE]);
static ONLINE_MASK: AtomicU64 = AtomicU64::new(0);

unsafe extern "C" {
    static ap_trampoline_start: u8;
    static ap_trampoline_end: u8;
    static ap_boot_cr3: u8;
    static ap_boot_stack: u8;
    static ap_boot_entry: u8;
    static ap_boot_id: u8;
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
    super::init_idt();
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

    ONLINE_MASK.fetch_or(1_u64 << actual_id, Ordering::Release);
    crate::println!("[gflux-r0] cpu{} online (pinned idle)", actual_id);
    super::halt()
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
