//! Entry, boot and TLB assembly linked into the host image.
use crate::entry::{NOTIFY_RETURN_VECTOR, NOTIFY_VECTOR, SIDECAR_REQUEST_VECTOR};
use core::arch::global_asm;

global_asm!(include_str!("boot.S"),
    kernel_window = const crate::mm::layout::KERNEL_WINDOW,
    probe_physical_start = const crate::mm::layout::PROBE_PHYSICAL_START,
    options(att_syntax));
global_asm!(include_str!("ap_trampoline.S"), options(att_syntax));
global_asm!(include_str!("gdt.S"), options(att_syntax));
global_asm!(include_str!("trap.S"),
    tlb_vector = const crate::mm::shootdown::VECTOR,
    sidecar_vector = const crate::cpu::timer::VECTOR,
    notify_vector = const NOTIFY_VECTOR,
    notify_return_vector = const NOTIFY_RETURN_VECTOR,
    sidecar_request_vector = const SIDECAR_REQUEST_VECTOR,
    device_vector = const crate::io::irq_routes::HARD_VECTOR,
    device_slots = const crate::io::irq_routes::SLOTS,
    options(att_syntax));
global_asm!(include_str!("tlb.S"), options(att_syntax));
global_asm!(include_str!("syscall.S"),
    syscall_max = const gflux_abi::uos::syscall::SYSCALL_MAX_OPCODE,
    options(att_syntax));

global_asm!(include_str!("handoff.S"),
    cpu_register = const gflux_abi::uos::syscall::Syscall::CpuRegister as u64,
    options(att_syntax));
