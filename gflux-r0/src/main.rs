#![no_std]
#![no_main]

mod arch {
    pub mod x86_64;
}
mod serial;

use core::panic::PanicInfo;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;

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
    let features = arch::x86_64::cpu_features();
    println!(
        "  cpu.apic={} cpu.x2apic={} cpu.vmx={} cpu.pku={}",
        features.apic, features.x2apic, features.vmx, features.pku
    );
    println!("[gflux-r0] idt ready; boot milestone M0 complete");
    arch::x86_64::halt()
}

#[unsafe(no_mangle)]
pub extern "C" fn gflux_page_fault(address: u64, error: u64, rip: u64) -> ! {
    println!(
        "[gflux-r0] fatal page fault: address={:#018x} error={:#x} rip={:#018x}",
        address, error, rip
    );
    arch::x86_64::halt()
}

#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-r0] panic: {}", info);
    arch::x86_64::halt()
}
