use crate::println;
#[cfg(all(not(test), target_os = "none"))]
use core::panic::PanicInfo;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;

#[unsafe(no_mangle)]
pub extern "C" fn gflux_main(boot_magic: u32, boot_info: u32) -> ! {
    crate::boot::profile::mark("r0.entry");
    crate::io::serial::init();
    println!("[gflux-monitor] boot");
    println!("  multiboot.magic={:#010x}", boot_magic);
    println!("  multiboot.info={:#010x}", boot_info);

    if boot_magic != MULTIBOOT_BOOTLOADER_MAGIC {
        println!("[gflux-monitor] fatal: invalid Multiboot bootloader magic");
        crate::halt();
    }

    crate::cpu::idt::init_idt();
    let mpk_enabled = crate::cpu::pkru::enable();

    let features = crate::cpu::cpu_features();
    println!(
        "  cpu.apic={} cpu.x2apic={} cpu.vmx={} cpu.pku={}",
        features.apic, features.x2apic, features.vmx, features.pku
    );
    println!(
        "[gflux-monitor] mpk {}",
        if mpk_enabled {
            "enabled"
        } else {
            "unavailable"
        }
    );
    crate::boot::profile::mark("stage.begin");
    unsafe {
        crate::boot::stage(boot_info);
    }
    crate::boot::profile::mark("stage.end");
    crate::boot::profile::mark("early_probes.begin");
    crate::boot::tests::run_early();
    crate::boot::profile::mark("early_probes.end");
    crate::boot::profile::mark("aps.begin");
    let (online, bsp_id) = crate::cpu::smp::bring_up_aps();
    crate::boot::profile::mark("aps.end");
    println!(
        "[gflux-monitor] smp ready: bsp={} online={}",
        bsp_id, online
    );
    let cpu_mask = crate::boot::initialize_r0cpu_pool(bsp_id);
    crate::boot::profile::mark("cpu_probes.begin");
    crate::boot::tests::run_cpus(online, bsp_id, cpu_mask);
    crate::boot::profile::mark("cpu_probes.end");
    let ready_mask = crate::boot::cpus::verify_cpu_mailbox(cpu_mask);
    println!(
        "[gflux-monitor] boot CPU mailbox ready: r3_cpu_mask={:#x}",
        ready_mask
    );
    crate::boot::retire_boot_identity();
    crate::boot::profile::mark("devices.begin");
    crate::io::pci::initialize();
    crate::boot::profile::mark("devices.end");
    crate::boot::profile::mark("image.begin");
    let linux_entry = crate::boot::load_linux_image(boot_info);
    crate::boot::profile::mark("image.end");
    let timer_ticks = crate::sidecar::timer::initialize();
    println!(
        "[gflux-monitor] sidecar ready: cpu={} r3_cpu_mask={:#x} timer_ticks={}",
        bsp_id, cpu_mask, timer_ticks
    );
    println!("[gflux-monitor] boot complete");
    if let Some(entry) = linux_entry {
        crate::boot::start_linux(entry, cpu_mask);
    }
    crate::sidecar::run()
}

#[cfg(all(not(test), target_os = "none"))]
#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-monitor] panic: {}", info);
    crate::halt()
}
