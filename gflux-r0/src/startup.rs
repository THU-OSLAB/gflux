use crate::println;
use core::panic::PanicInfo;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;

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

    let features = crate::cpu_features();
    println!(
        "  cpu.apic={} cpu.x2apic={} cpu.vmx={} cpu.pku={}",
        features.apic, features.x2apic, features.vmx, features.pku
    );
    println!(
        "[gflux-r0] mpk {}",
        if mpk_enabled {
            "enabled"
        } else {
            "unavailable"
        }
    );
    unsafe {
        crate::instance::stage(boot_info);
    }
    crate::boot_tests::run_early();
    let (online, bsp_id) = crate::bring_up_aps();
    println!("[gflux-r0] smp ready: bsp={} online={}", bsp_id, online);
    let cpu_mask = crate::initialize_r0cpu_pool(bsp_id);
    crate::boot_tests::run_cpus(online, bsp_id, cpu_mask);
    let ready_mask = crate::verify_cpu_mailbox(cpu_mask);
    println!(
        "[gflux-r0] boot CPU mailbox ready: r3_cpu_mask={:#x}",
        ready_mask
    );
    crate::retire_boot_identity();
    crate::initialize_devices();
    let linux_entry = crate::load_linux_image(boot_info);
    let timer_ticks = crate::initialize_sidecar();
    println!(
        "[gflux-r0] sidecar ready: cpu={} r3_cpu_mask={:#x} timer_ticks={}",
        bsp_id, cpu_mask, timer_ticks
    );
    println!("[gflux-r0] boot complete");
    if let Some(entry) = linux_entry {
        crate::start_linux(entry, cpu_mask);
    }
    crate::run_sidecar()
}

#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-r0] panic: {}", info);
    crate::halt()
}
