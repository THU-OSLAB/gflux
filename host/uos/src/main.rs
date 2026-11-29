#![cfg_attr(all(not(test), target_os = "none"), no_std)]
#![cfg_attr(not(test), no_main)]
use core::arch::asm;
#[cfg(not(test))]
mod arch;
mod boot;
mod cpu;
mod entry;
mod instance;
mod io;
mod mm;
mod sched;
mod sidecar;
mod sync;
pub const MAX_CPUS: usize = gflux_abi::uos::abi::MAX_HOST_CPUS;

pub fn halt() -> ! {
    loop {
        unsafe { asm!("cli; hlt", options(nomem, nostack)) };
    }
}
