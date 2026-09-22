#![no_std]
#![no_main]

mod arch {
    pub mod x86_64;
}
mod serial;

use core::panic::PanicInfo;
use gflux_r0::notify::SoftUintr;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;
static BOOT_NOTIFY: SoftUintr = SoftUintr::new();

#[unsafe(no_mangle)]
pub extern "C" fn gflux_main(boot_magic: u32, boot_info: u32) -> ! {
    serial::init();
    println!("[gflux-r0] boot");
    println!("  multiboot.magic={:#010x}", boot_magic);
    println!("  multiboot.info={:#010x}", boot_info);

    if boot_magic != MULTIBOOT_BOOTLOADER_MAGIC {
        println!("[gflux-r0] fatal: invalid Multiboot bootloader magic");
        arch::x86_64::halt();
    }

    arch::x86_64::init_idt();
    let mpk_enabled = arch::x86_64::enable_mpk();
    let posted_while_disabled = BOOT_NOTIFY.notify(1 << 5);
    let requested_on_enable = BOOT_NOTIFY.enable();
    let claimed = BOOT_NOTIFY.try_claim();
    let pending_after_return = BOOT_NOTIFY.complete(false);
    if posted_while_disabled || !requested_on_enable || claimed != Some(5) || pending_after_return {
        println!("[gflux-r0] fatal: software-UINTR state self-check failed");
        arch::x86_64::halt();
    }

    let features = arch::x86_64::cpu_features();
    println!(
        "  cpu.apic={} cpu.x2apic={} cpu.vmx={} cpu.pku={}",
        features.apic, features.x2apic, features.vmx, features.pku
    );
    println!("[gflux-r0] software-UINTR state machine ready");
    println!(
        "[gflux-r0] mpk {}",
        if mpk_enabled {
            "enabled"
        } else {
            "unavailable"
        }
    );
    let tlb = arch::x86_64::address_space_self_test();
    println!(
        "[gflux-r0] address-space switch passed: pcid={} invpcid={}",
        tlb.pcid, tlb.invpcid
    );
    let (online, bsp_id) = arch::x86_64::bring_up_aps();
    println!("[gflux-r0] smp ready: bsp={} online={}", bsp_id, online);
    let worker_mask = arch::x86_64::initialize_core_pool(bsp_id);
    arch::x86_64::tlb_shootdown_self_test(online, bsp_id);
    arch::x86_64::page_fault_self_test(online, bsp_id);
    arch::x86_64::irq_enable_self_test(online, bsp_id);
    arch::x86_64::notification_send_self_test(worker_mask);
    arch::x86_64::cooperative_tlb_self_test(online, bsp_id);
    arch::x86_64::mpk_return_self_test(online, bsp_id);
    arch::x86_64::ipi_self_test(online, bsp_id);
    arch::x86_64::benchmark_ipi(online, bsp_id);
    arch::x86_64::pending_notification_self_test(online, bsp_id);
    let ready_mask = arch::x86_64::verify_worker_mailbox(worker_mask);
    println!(
        "[gflux-r0] sidecar mailbox ready: workers={:#x}",
        ready_mask
    );
    arch::x86_64::retire_boot_identity();
    arch::x86_64::initialize_devices();
    let linux_entry = arch::x86_64::load_linux_image(boot_info);
    let timer_ticks = arch::x86_64::initialize_sidecar();
    println!(
        "[gflux-r0] sidecar ready: cpu={} workers={:#x} timer_ticks={}",
        bsp_id, worker_mask, timer_ticks
    );
    println!("[gflux-r0] boot complete");
    if let Some(entry) = linux_entry {
        arch::x86_64::start_linux(entry, worker_mask);
    }
    arch::x86_64::run_sidecar()
}

#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-r0] panic: {}", info);
    arch::x86_64::halt()
}
