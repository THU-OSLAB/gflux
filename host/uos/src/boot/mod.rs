//! BSP construction and publication of the guest deployment.
mod arena;
pub(crate) mod cpu_assignment;
pub(crate) mod cpus;
mod deploy;
pub(crate) mod handoff;
mod linux_image;
pub(crate) mod mailbox;
pub(crate) mod manifest;
mod plan;
use crate::mm::layout::physical_pointer;
pub(crate) use arena::{ArenaBacking, BootArena};
use core::ptr::read_unaligned;
pub fn requested_memory(info_address: u32) -> Option<u64> {
    let info = unsafe {
        read_unaligned(physical_pointer::<linux_image::MultibootPrefix>(u64::from(
            info_address,
        )))
    };
    linux_image::requested_guest_memory(&info).expect("invalid instance memory size")
}

fn load_linux_image(multiboot_info: u32) -> Option<u64> {
    let host_cpus =
        crate::cpu::smp::online_mask() & !(1 << crate::cpu::lapic::LocalApic::current().id());
    let entry =
        unsafe { deploy::load(host_cpus).or_else(|| linux_image::load_single(multiboot_info)) };
    if entry.is_some() {
        crate::mm::syscall::initialize();
    }
    entry
}

pub fn start_linux(entry: u64, cpu_mask: u64) {
    if crate::instance::shared_image() {
        crate::instance::start_all();
        return;
    }
    let info = unsafe { linux_image::prepare_runtime(entry, cpu_mask) };
    crate::entry::notify::start_linux(1, entry, info, cpu_mask);
}

pub(crate) fn initialize_host_cpu_pool(bsp_id: u8) -> u64 {
    let assignment = cpus::initialize_host_cpu_pool(crate::cpu::smp::online_mask(), bsp_id);
    crate::cpu::smp::bind_notification_assignment(assignment);
    assignment.host_cpu_mask
}

use gflux_abi::uos::boot::{BOOT_MAGIC, BOOT_RESERVED_CAPACITY, BOOT_VERSION, BootInfo};
const _: () = assert!(crate::mm::layout::USER_RESERVED.len() <= BOOT_RESERVED_CAPACITY);

const fn boot_reserved_ranges() -> [gflux_abi::uos::boot::ReservedRange; BOOT_RESERVED_CAPACITY] {
    let mut ranges =
        [gflux_abi::uos::boot::ReservedRange { start: 0, end: 0 }; BOOT_RESERVED_CAPACITY];
    let mut index = 0;
    while index < crate::mm::layout::USER_RESERVED.len() {
        ranges[index] = crate::mm::layout::USER_RESERVED[index];
        index += 1;
    }
    ranges
}

pub(crate) const BOOT_INFO: BootInfo = BootInfo {
    magic: BOOT_MAGIC,
    version: BOOT_VERSION,
    size: size_of::<BootInfo>() as u16,
    cpu_id: 0,
    cpu_count: 1,
    memory_start: crate::mm::layout::LINUX_RAM_START,
    // Filled from the bootloader's actual RAM capacity before entry.
    memory_size: 0,
    tsc_hz: 0,
    reserved_count: crate::mm::layout::USER_RESERVED.len() as u64,
    reserved: boot_reserved_ranges(),
    pt_start: 0,
    pt_size: 0,
    pt_bootstrap_pages: 0,
    rtc_seconds: u64::MAX,
    rtc_tsc: 0,
    physical_bias: 0,
    instance_id: 1,
    shared_segments: 0,
    shared_count: 0,
    seed_state: 0,
};

use crate::println;
#[cfg(all(not(test), target_os = "none"))]
use core::panic::PanicInfo;

const MULTIBOOT_BOOTLOADER_MAGIC: u32 = 0x2badb002;

#[unsafe(no_mangle)]
pub extern "C" fn gflux_main(boot_magic: u32, boot_info: u32) -> ! {
    crate::io::serial::init();
    println!("[gflux-uos] boot");
    println!("  multiboot.magic={:#010x}", boot_magic);
    println!("  multiboot.info={:#010x}", boot_info);

    if boot_magic != MULTIBOOT_BOOTLOADER_MAGIC {
        println!("[gflux-uos] fatal: invalid Multiboot bootloader magic");
        crate::halt();
    }

    crate::cpu::idt::init_idt();

    let features = crate::cpu::cpu_features();
    println!(
        "  cpu.apic={} cpu.x2apic={} cpu.vmx={}",
        features.apic, features.x2apic, features.vmx
    );
    unsafe {
        plan::stage(boot_info);
    }
    let (online, bsp_id) = crate::cpu::smp::bring_up_aps();
    println!("[gflux-uos] smp ready: bsp={} online={}", bsp_id, online);
    let cpu_mask = initialize_host_cpu_pool(bsp_id);
    cpus::wait_for_cpu_ready(cpu_mask);
    println!(
        "[gflux-uos] boot CPU mailbox ready: host_cpu_mask={:#x}",
        cpu_mask
    );
    linux_image::retire_boot_identity();
    crate::io::pci::initialize();
    let linux_entry = load_linux_image(boot_info);
    crate::cpu::timer::initialize();
    println!(
        "[gflux-uos] sidecar ready: cpu={} host_cpu_mask={:#x}",
        bsp_id, cpu_mask
    );
    println!("[gflux-uos] boot complete");
    if let Some(entry) = linux_entry {
        start_linux(entry, cpu_mask);
    }
    crate::sidecar::run()
}

#[cfg(all(not(test), target_os = "none"))]
#[panic_handler]
fn panic(info: &PanicInfo<'_>) -> ! {
    println!("[gflux-uos] panic: {}", info);
    crate::halt()
}
