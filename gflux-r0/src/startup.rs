use crate::println;
use core::panic::PanicInfo;
use gflux_r0::notify::SoftUintr;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;
static BOOT_NOTIFY: SoftUintr = SoftUintr::new();

#[unsafe(no_mangle)]
pub extern "C" fn gflux_main(boot_magic: u32, boot_info: u32) -> ! {
    crate::serial::init();
    println!("[gflux-r0] boot");
    println!("  multiboot.magic={:#010x}", boot_magic);
    println!("  multiboot.info={:#010x}", boot_info);

    if boot_magic != MULTIBOOT_BOOTLOADER_MAGIC {
        println!("[gflux-r0] fatal: invalid Multiboot bootloader magic");
        crate::halt();
    }

    crate::init_idt();
    let mpk_enabled = crate::enable_mpk();
    let posted_while_disabled = BOOT_NOTIFY.notify(1 << 5);
    let requested_on_enable = BOOT_NOTIFY.enable();
    let claimed = BOOT_NOTIFY.try_claim();
    let pending_after_return = BOOT_NOTIFY.complete(false);
    if !posted_while_disabled || !requested_on_enable || claimed != Some(5) || pending_after_return
    {
        println!("[gflux-r0] fatal: software-UINTR state self-check failed");
        crate::halt();
    }

    let features = crate::cpu_features();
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
    let tlb = crate::address_space_self_test();
    println!(
        "[gflux-r0] address-space switch passed: pcid={} invpcid={}",
        tlb.pcid, tlb.invpcid
    );
    let (online, bsp_id) = crate::bring_up_aps();
    println!("[gflux-r0] smp ready: bsp={} online={}", bsp_id, online);
    #[cfg(feature = "raw-ipi-bench")]
    crate::perf::raw_ipi::run(crate::smp::online_mask(), bsp_id);
    let worker_mask = crate::initialize_core_pool(bsp_id);
    crate::tlb_shootdown_self_test(online, bsp_id);
    crate::page_fault_self_test(online, bsp_id);
    crate::irq_enable_self_test(online, bsp_id);
    crate::notification_send_self_test(worker_mask);
    #[cfg(feature = "direct-ipi-bench")]
    crate::smp::direct_ipi_benchmark(worker_mask);
    crate::cooperative_tlb_self_test(online, bsp_id);
    crate::mpk_return_self_test(online, bsp_id);
    crate::ipi_self_test(online, bsp_id);
    crate::benchmark_ipi(online, bsp_id);
    crate::pending_notification_self_test(online, bsp_id);
    let ready_mask = crate::verify_worker_mailbox(worker_mask);
    println!(
        "[gflux-r0] sidecar mailbox ready: workers={:#x}",
        ready_mask
    );
    crate::retire_boot_identity();
    crate::initialize_devices();
    let linux_entry = crate::load_linux_image(boot_info);
    let timer_ticks = crate::initialize_sidecar();
    println!(
        "[gflux-r0] sidecar ready: cpu={} workers={:#x} timer_ticks={}",
        bsp_id, worker_mask, timer_ticks
    );
    println!("[gflux-r0] boot complete");
    if let Some(entry) = linux_entry {
        crate::start_linux(entry, worker_mask);
    }
    crate::run_sidecar()
}

#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-r0] panic: {}", info);
    crate::halt()
}
