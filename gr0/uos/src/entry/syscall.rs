//! Native CPL3 SYSCALL entry. R0-owned per-CPU stack and saved PKRU determine
//! authority; R3's writable task flags do not authorize an R0 operation.

use core::sync::atomic::{AtomicU64, Ordering};

use crate::abi::context;
use crate::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, R0_SYSCALL_TAG, Syscall};
use crate::cpu::mpk::GFLUX_KERNEL_PKRU;

use crate::entry::frame::InterruptFrame;

const EFER_SCE: u64 = 1;
const RFLAGS_TF: u64 = 1 << 8;
const RFLAGS_IF: u64 = 1 << 9;
const RFLAGS_DF: u64 = 1 << 10;
const RFLAGS_NT: u64 = 1 << 14;
const RFLAGS_AC: u64 = 1 << 18;

// The GS base is a bias from the high-half per-CPU template. Entry assembly
// uses these slots immediately after SWAPGS, before touching an R3 stack.
crate::cpu::percpu::def_percpu! {
    #[unsafe(no_mangle)]
    shared static GFLUX_SYSCALL_STACK_TOP: AtomicU64 = AtomicU64::new(0);
}
crate::cpu::percpu::def_percpu! {
    #[unsafe(no_mangle)]
    asm static GFLUX_SYSCALL_USER_RSP: u64 = 0;
}

unsafe extern "C" {
    fn gflux_syscall_entry();
}

pub fn set_stack_top(cpu: usize, top: u64) {
    assert!(top != 0 && top.is_multiple_of(16));
    unsafe { GFLUX_SYSCALL_STACK_TOP.remote(cpu) }.store(top, Ordering::Release);
}

pub fn install() {
    assert!(GFLUX_SYSCALL_STACK_TOP.current().load(Ordering::Acquire) != 0);
    let efer = unsafe { crate::cpu::msr::read(crate::cpu::msr::IA32_EFER) };
    unsafe {
        crate::cpu::msr::write(crate::cpu::msr::IA32_EFER, efer | EFER_SCE);
        // SYSRET64: CS = STAR[63:48] + 16, SS = STAR[63:48] + 8.
        let user_base = crate::cpu::gdt::USER_CODE_SELECTOR - 16;
        assert_eq!(user_base + 8, crate::cpu::gdt::USER_DATA_SELECTOR);
        crate::cpu::msr::write(
            crate::cpu::msr::IA32_STAR,
            (user_base << 48) | (u64::from(crate::cpu::gdt::KERNEL_CODE_SELECTOR) << 32),
        );
        crate::cpu::msr::write(
            crate::cpu::msr::IA32_LSTAR,
            gflux_syscall_entry as *const () as u64,
        );
        crate::cpu::msr::write(
            crate::cpu::msr::IA32_FMASK,
            RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC,
        );
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_syscall_bad_return() -> ! {
    crate::println!("[gflux-monitor] rejected noncanonical SYSCALL return RIP");
    crate::halt()
}

// Matches syscall.S: unchanged call continuations use SYSRET; frame transfers
// use IRET so handler/context RIP, RSP and RFLAGS come from the checked frame.
#[repr(u8)]
enum GateReturn {
    Sysret = 0,
    Iret = 1,
}

#[unsafe(no_mangle)]
extern "C" fn gflux_syscall_dispatch(frame: *mut InterruptFrame) -> GateReturn {
    let local = crate::entry::notify::syscall_state();
    let frame = unsafe { &mut *frame };
    // The return window may already have lowered PKRU. Authorization is the
    // registered window + protected task/root-bound record, never this opcode
    // alone. Recovery also restores the RCX/R11 clobbered by SYSCALL.
    if frame.rax == R0_SYSCALL_TAG | Syscall::ReturnPoll as u64 {
        let phase = frame.rdi;
        if crate::entry::return_path::assist(frame) {
            crate::entry::return_path::record_probe(phase);
            crate::entry::notify::poll_return_notifications(frame);
            crate::cpu::smp::validate_interrupt_return(frame);
            return GateReturn::Iret;
        }
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return GateReturn::Sysret;
    }
    if frame.cs & 3 != 3 || frame.rax & R0_SYSCALL_TAG == 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return GateReturn::Sysret;
    }
    frame.rax &= !R0_SYSCALL_TAG;
    // Bootstrap CPL3 probes own notification assignments before a Linux image is
    // admitted. All calls still share this entry, PKRU check and return path.
    if !local.is_linux()
        && frame.rax != Syscall::NotifySend as u64
        && frame.rax != Syscall::NotifyPoll as u64
        && frame.rax != Syscall::CpuRegister as u64
    {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return GateReturn::Sysret;
    }
    let Ok(original_pkru) = crate::cpu::pkru::enter_r0_domain() else {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return GateReturn::Sysret;
    };
    if crate::instance::linux_mpk_filter() && original_pkru != GFLUX_KERNEL_PKRU {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        assert!(crate::cpu::pkru::restore_domain(original_pkru));
        return GateReturn::Sysret;
    }
    local.count(crate::abi::PathCounter::Syscalls);
    let operation = match Syscall::try_from(frame.rax) {
        Ok(operation) => operation,
        Err(()) => {
            frame.rax = GATE_INVALID_ARGUMENT as u64;
            assert!(crate::cpu::pkru::restore_domain(original_pkru));
            return GateReturn::Sysret;
        }
    };
    match operation {
        Syscall::ImagePrivate => {
            frame.rax = crate::instance::current().map_or(GATE_INVALID_ARGUMENT, |i| {
                if frame.rdi == 0 {
                    i.memory().image_pages().copied_pages() as i64
                } else if frame.rdi < crate::mm::layout::R3_DIRECT_BASE {
                    crate::instance::image::pages::seed_virtual(frame.rdi)
                        .map_or(GATE_INVALID_ARGUMENT, |p| p as i64)
                } else {
                    i.memory()
                        .image_pages()
                        .materialize(i.memory(), frame.rdi)
                        .map_or(GATE_INVALID_ARGUMENT, |p| p as i64)
                }
            }) as u64;
        }

        Syscall::CpuStats => {
            let snapshot = crate::sched::stats_snapshot();
            let bytes = unsafe {
                core::slice::from_raw_parts(snapshot.as_ptr().cast(), size_of_val(&snapshot))
            };
            frame.rax = if frame.rsi == bytes.len() as u64
                && unsafe { crate::mm::image::copy_to_kernel_buffer(frame.rdi, bytes) }
            {
                0
            } else {
                GATE_INVALID_ARGUMENT as u64
            };
        }
        Syscall::CpuIdle => {
            if frame.rdi != 0 || frame.rsi != 0 {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                frame.rax = 0;
                let pkru = crate::sched::idle(frame, original_pkru);
                crate::entry::notify::resume_resident_pending(frame, pkru);
                crate::cpu::smp::validate_interrupt_return(frame);
                return GateReturn::Iret;
            }
        }
        Syscall::ReturnPoll => frame.rax = GATE_PERMISSION_DENIED as u64,
        Syscall::ContextResume => match crate::entry::return_path::resume(frame) {
            Ok(()) => {
                local.count(crate::abi::PathCounter::ContextResume);
                return GateReturn::Iret;
            }
            Err(error) => frame.rax = error as u64,
        },
        Syscall::CpuRegister => {
            frame.rax = if local.is_linux() {
                crate::entry::registration::register(frame.rdi)
            } else {
                crate::cpu::smp::register_bootstrap_handlers(
                    frame.rdi, frame.rsi, frame.rdx, frame.r10,
                )
            } as u64;
        }
        Syscall::NotifyPoll => {
            if frame.rdi != 0 {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                // Initialize the result before saving a notification frame.
                // No pending work retains the common SYSRET path; delivery
                // changes RIP/RSP/RFLAGS and requires the checked IRET path.
                frame.rax = 0;
                if crate::entry::notify::poll_notifications(frame, original_pkru) {
                    crate::cpu::smp::validate_interrupt_return(frame);
                    return GateReturn::Iret;
                }
            }
        }
        Syscall::NotifySend => {
            local.count(crate::abi::PathCounter::NotifySends);
            frame.rax = crate::entry::notify::send_notification(frame.rdi, frame.rsi) as u64;
        }
        Syscall::MsixRead | Syscall::MsixWrite | Syscall::IrqBind | Syscall::IrqUnbind => {
            frame.rax = crate::io::device_irq::syscall(
                operation, frame.rdi, frame.rsi, frame.rdx, frame.r10,
            ) as u64;
        }
        Syscall::MmioClassify => {
            frame.rax = crate::io::pci::classify_mmio(frame.rdi, frame.rsi) as u64;
        }
        Syscall::PciRead | Syscall::PciWrite => {
            frame.rax = crate::io::pci::syscall(
                operation == Syscall::PciWrite,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64;
        }
        Syscall::ConsoleSubscribe | Syscall::ConsoleRead => {
            frame.rax =
                crate::io::console::syscall(operation, frame.rdi, frame.rsi, local.id() as u8)
                    as u64;
        }
        Syscall::PathCounters => {
            let counters = local.path_snapshot();
            let bytes = unsafe {
                core::slice::from_raw_parts(counters.as_ptr().cast(), size_of_val(&counters))
            };
            let length = frame.rsi as usize;
            frame.rax = if length == bytes.len()
                && unsafe { crate::mm::image::copy_to_kernel_buffer(frame.rdi, &bytes[..length]) }
            {
                0
            } else {
                GATE_INVALID_ARGUMENT as u64
            };
        }
        Syscall::ConsoleWrite => {
            frame.rax = crate::io::console::write(frame.rdi, frame.rsi, frame.rdx) as u64
        }
        Syscall::CpuStop => {
            if crate::instance::elastic_enabled() {
                crate::entry::notify::stop_resident(frame.rdi);
                let pkru = crate::sched::stop(frame);
                crate::entry::notify::resume_resident_pending(frame, pkru);
                crate::cpu::smp::validate_interrupt_return(frame);
                return GateReturn::Iret;
            }
            crate::entry::notify::stop_current_cpu(frame.rdi);
        }
        Syscall::TimerRegister => {
            local.count(crate::abi::PathCounter::TimerSyscalls);
            frame.rax = local.register_timer(frame.rdi) as u64;
        }
        Syscall::MmCreate => {
            frame.rax = crate::mm::create(local.owner(), frame.rdi, frame.rsi) as u64
        }
        Syscall::MmDestroy => frame.rax = crate::mm::destroy(local.owner(), frame.rdi) as u64,
        Syscall::MmSwitch => {
            local.count(crate::abi::PathCounter::MmSwitches);
            frame.rax = crate::mm::switch(local.owner(), local.id() as u8, frame.rdi) as u64;
        }
        Syscall::MmRoot => {
            frame.rax = crate::mm::current_root(local.owner(), local.id() as u8, frame.rdi) as u64
        }
        Syscall::MmInvalidate => {
            local.count(crate::abi::PathCounter::MmFences);
            frame.rax = crate::mm::invalidate(
                local.owner(),
                local.id() as u8,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64
        }
        Syscall::SetGsBase => {
            // The R0 entry has swapped GS: update the inactive CPL3 base, never
            // this monitor's active per-CPU base. Authorization above must
            // precede the MSR write, including for canonical but hostile input.
            if frame.rdi >= context::USER_LIMIT {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                unsafe { crate::cpu::msr::write(crate::cpu::msr::IA32_KERNEL_GS_BASE, frame.rdi) };
                crate::entry::notify::set_linux_gs_base(frame.rdi);
                frame.rax = 0;
            }
        }
    }
    assert!(crate::cpu::pkru::restore_domain(original_pkru));
    GateReturn::Sysret
}
