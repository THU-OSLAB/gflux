//! BSP construction and publication of the R3 deployment.
mod arena;
pub(crate) mod cpu_assignment;
pub(crate) mod cpus;
mod legacy;
mod loader;
pub(crate) mod mailbox;
pub(crate) mod manifest;
mod plan;
mod startup;
pub(crate) mod tests;
use crate::mm::layout::physical_pointer;
pub(crate) use arena::{ArenaBacking, BootArena};
use core::ptr::read_unaligned;
pub(crate) use plan::stage;
pub fn requested_memory(info_address: u32) -> Option<u64> {
    let info = unsafe {
        read_unaligned(physical_pointer::<legacy::MultibootPrefix>(u64::from(
            info_address,
        )))
    };
    legacy::requested_r3_memory(&info).expect("invalid instance memory size")
}

pub fn select_high_memory(info_address: u32, flags: u32, size: u64) -> Option<(u64, u64)> {
    legacy::select_high_ram(info_address, flags, size)
}

pub unsafe fn load_image(info: u32) -> Option<u64> {
    let workers =
        crate::cpu::smp::online_mask() & !(1 << crate::cpu::lapic::LocalApic::current().id());
    unsafe { loader::load(workers).or_else(|| legacy::load_single(info)) }
}

pub unsafe fn prepare_single(entry: u64, cpu_mask: u64) -> u64 {
    unsafe { legacy::prepare_runtime(entry, cpu_mask) }
}

pub fn retire_boot_identity() {
    legacy::retire_boot_identity();
}

pub fn load_linux_image(multiboot_info: u32) -> Option<u64> {
    let entry = unsafe { load_image(multiboot_info) };
    if entry.is_some() {
        crate::mm::initialize();
    }
    entry
}

pub fn start_linux(entry: u64, cpu_mask: u64) {
    if crate::instance::shared_image() {
        crate::instance::start_all();
        return;
    }
    profile::mark("runtime.begin");
    let info = unsafe { prepare_single(entry, cpu_mask) };
    profile::mark("runtime.end");
    profile::dump();
    crate::entry::notify::start_linux(1, entry, info, cpu_mask);
}

#[cfg(feature = "boot-profile")]
pub(crate) mod profile;
#[cfg(not(feature = "boot-profile"))]
pub(crate) mod profile {
    #[inline(always)]
    pub fn mark(_name: &'static str) {}

    #[inline(always)]
    pub fn instance(_owner: u64, _phase: &'static str) {}

    #[inline(always)]
    pub fn dump() {}
}

pub(crate) fn initialize_r0cpu_pool(bsp_id: u8) -> u64 {
    let assignment = cpus::initialize_r0cpu_pool(crate::cpu::smp::online_mask(), bsp_id);
    crate::cpu::smp::bind_notification_assignment(assignment);
    assignment.r0cpu_mask
}
