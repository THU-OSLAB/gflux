#![cfg_attr(all(not(test), target_os = "none"), no_std)]
#![cfg_attr(not(test), no_main)]
#[cfg(not(test))]
use crate::abi::{
    FAULT_RETURN_VECTOR, FAULT_SUCCESS_VECTOR, MPK_APP_READY_VECTOR, NOTIFY_RETURN_VECTOR,
    NOTIFY_VECTOR, SIDECAR_REQUEST_VECTOR,
};
use core::arch::asm;
#[cfg(not(test))]
use core::arch::global_asm;
mod abi;
mod boot;
mod cpu;
mod entry;
mod instance;
mod io;
mod mm;
mod perf;
mod sched;
mod sidecar;
mod sync;
pub const MAX_CPUS: usize = crate::abi::GFLUX_MAX_R0CPUS;

#[cfg(not(test))]
global_asm!(include_str!("boot/boot.S"),
    kernel_window = const crate::mm::layout::KERNEL_WINDOW,
    probe_physical_start = const crate::mm::layout::PROBE_PHYSICAL_START,
    options(att_syntax));
#[cfg(not(test))]
global_asm!(include_str!("cpu/ap_trampoline.S"), options(att_syntax));
#[cfg(not(test))]
global_asm!(include_str!("cpu/gdt.S"), options(att_syntax));
#[cfg(not(test))]
global_asm!(include_str!("entry/trap.S"),
    tlb_vector = const mm::shootdown::VECTOR,
    sidecar_vector = const crate::cpu::timer::VECTOR,
    notify_vector = const NOTIFY_VECTOR,
    notify_return_vector = const NOTIFY_RETURN_VECTOR,
    fault_return_vector = const FAULT_RETURN_VECTOR,
    fault_success_vector = const FAULT_SUCCESS_VECTOR,
    mpk_ready_vector = const MPK_APP_READY_VECTOR,
    sidecar_request_vector = const SIDECAR_REQUEST_VECTOR,
    device_vector = const crate::io::irq_routes::HARD_VECTOR,
    device_slots = const crate::io::irq_routes::SLOTS,
    options(att_syntax));
#[cfg(not(test))]
global_asm!(include_str!("mm/tlb.S"), options(att_syntax));
#[cfg(not(test))]
global_asm!(include_str!("entry/syscall.S"),
    syscall_max = const crate::abi::SYSCALL_MAX_OPCODE,
    options(att_syntax));

pub fn halt() -> ! {
    loop {
        unsafe { asm!("cli; hlt", options(nomem, nostack)) };
    }
}
