//! Dispatch SYSCALLs from the switcher's supervisor stack.
use core::sync::atomic::{AtomicU64, Ordering};

use gflux_abi::linux::switcher::{EXIT_SYSCALL, HYPERCALL_KERNEL_RET, HYPERCALL_RUN};
use gflux_abi::uos::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, HOST_SYSCALL_TAG};
use gflux_abi::uos::syscall::Syscall;

use super::frame::InterruptFrame;
use crate::cpu::switcher::{self, AddressWidth, Exit};

const EFER_SCE: u64 = 1;
const RFLAGS_TF: u64 = 1 << 8;
const RFLAGS_IF: u64 = 1 << 9;
const RFLAGS_DF: u64 = 1 << 10;
const RFLAGS_NT: u64 = 1 << 14;
const RFLAGS_AC: u64 = 1 << 18;

// The GS base is a bias from the high-half per-CPU template. Entry assembly
// uses these slots immediately after SWAPGS, before touching a guest stack.
crate::cpu::percpu::def_percpu! {
    #[unsafe(no_mangle)]
    pub(crate) shared static GFLUX_SYSCALL_STACK_TOP: AtomicU64 = AtomicU64::new(0);
}
crate::cpu::percpu::def_percpu! {
    #[unsafe(no_mangle)]
    pub(crate) asm static GFLUX_SYSCALL_USER_RSP: u64 = 0;
}

unsafe extern "C" {
    fn gflux_switcher_syscall();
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
            gflux_switcher_syscall as *const () as u64,
        );
        crate::cpu::msr::write(
            crate::cpu::msr::IA32_FMASK,
            RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC,
        );
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_switcher_syscall_dispatch(frame: &mut InterruptFrame) {
    if switcher::in_app() {
        let nr = frame.gpr.rax;
        switcher::stop_app(
            &mut frame.gpr,
            &mut frame.ret,
            nr,
            Exit::reason(EXIT_SYSCALL),
        );
        return;
    }
    let width = AddressWidth::active();
    frame.ret = width.guest_return(frame.ret.rip, frame.ret.rsp, frame.ret.rflags);
    match frame.gpr.rax {
        HYPERCALL_RUN => switcher::run(frame, &width),
        HYPERCALL_KERNEL_RET => switcher::kernel_ret(frame, &width),
        op if op & HOST_SYSCALL_TAG != 0 => dispatch_host_op(&mut frame.gpr, &width),
        _ => frame.gpr.rax = GATE_INVALID_ARGUMENT as u64,
    }
}

fn dispatch_host_op(frame: &mut crate::entry::frame::GeneralRegisters, width: &AddressWidth) {
    let local = crate::entry::notify::syscall_state();
    frame.rax &= !HOST_SYSCALL_TAG;
    let operation = match Syscall::try_from(frame.rax) {
        Ok(operation) => operation,
        Err(()) => {
            frame.rax = GATE_INVALID_ARGUMENT as u64;
            return;
        }
    };
    match operation {
        Syscall::ImagePrivate => {
            frame.rax = crate::instance::current().map_or(GATE_INVALID_ARGUMENT, |i| {
                if frame.rdi == 0 {
                    i.memory().image_pages().copied_pages() as i64
                } else if frame.rdi < crate::mm::layout::GUEST_DIRECT_BASE {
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
        Syscall::Halt => {
            frame.rax = if frame.rdi == 0 {
                switcher::halt()
            } else {
                GATE_INVALID_ARGUMENT
            } as u64;
        }
        Syscall::SwitcherState => {
            frame.rax = crate::cpu::switcher::register(frame.rdi) as u64;
        }
        Syscall::Post => {
            let cpu = frame.rdi & 0xffff_ffff;
            let vector = frame.rdi >> 32;
            frame.rax = if vector < u64::BITS as u64
                && crate::cpu::switcher::post_remote(cpu, vector as u8)
            {
                0
            } else {
                GATE_PERMISSION_DENIED as u64
            };
        }
        Syscall::CpuStop => crate::entry::notify::stop_current_cpu(frame.rdi),
        Syscall::TimerRegister => {
            frame.rax = local.register_timer(frame.rdi) as u64;
        }
        Syscall::MmCreate => {
            frame.rax = crate::mm::syscall::create(local.owner(), frame.rdi, frame.rsi) as u64
        }
        Syscall::MmDestroy => {
            frame.rax = crate::mm::syscall::destroy(local.owner(), frame.rdi) as u64
        }
        Syscall::MmSwitch => {
            frame.rax =
                crate::mm::syscall::switch(local.owner(), local.id() as u8, frame.rdi) as u64;
        }
        Syscall::MmRoot => {
            frame.rax =
                crate::mm::syscall::current_root(local.owner(), local.id() as u8, frame.rdi) as u64;
        }
        Syscall::MmInvalidate => {
            frame.rax = crate::mm::syscall::invalidate(
                local.owner(),
                local.id() as u8,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64;
        }
        Syscall::SetGsBase => {
            // Entry has swapped GS: the argument is the inactive CPL3 base.
            if !width.contains(frame.rdi) {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                unsafe { crate::cpu::msr::write(crate::cpu::msr::IA32_KERNEL_GS_BASE, frame.rdi) };
                frame.rax = 0;
            }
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
        Syscall::ConsoleWrite => {
            frame.rax = crate::io::console::write(frame.rdi, frame.rsi, frame.rdx) as u64
        }
    }
}
