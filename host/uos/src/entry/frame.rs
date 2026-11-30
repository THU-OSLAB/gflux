//! Register records in the x86 interrupt/syscall assembly layout.
use core::arch::asm;

use gflux_abi::linux::switcher::UserFrame;

use crate::cpu::gdt::{USER_CODE_SELECTOR, USER_DATA_SELECTOR};
use crate::cpu::msr;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct GeneralRegisters {
    // Field order must match the pushes in trap.S and switcher.S.
    pub(crate) r15: u64,
    pub(crate) r14: u64,
    pub(crate) r13: u64,
    pub(crate) r12: u64,
    pub(crate) r11: u64,
    pub(crate) r10: u64,
    pub(crate) r9: u64,
    pub(crate) r8: u64,
    pub(crate) rdi: u64,
    pub(crate) rsi: u64,
    pub(crate) rbp: u64,
    pub(crate) rbx: u64,
    pub(crate) rdx: u64,
    pub(crate) rcx: u64,
    pub(crate) rax: u64,
}

impl From<&UserFrame> for GeneralRegisters {
    fn from(regs: &UserFrame) -> Self {
        Self {
            r15: regs.r15,
            r14: regs.r14,
            r13: regs.r13,
            r12: regs.r12,
            r11: regs.r11,
            r10: regs.r10,
            r9: regs.r9,
            r8: regs.r8,
            rdi: regs.di,
            rsi: regs.si,
            rbp: regs.bp,
            rbx: regs.bx,
            rdx: regs.dx,
            rcx: regs.cx,
            rax: regs.ax,
        }
    }
}

impl GeneralRegisters {
    pub(crate) fn capture(self, ret: ReturnFrame, orig_ax: u64) -> UserFrame {
        let fsbase: u64;
        unsafe { asm!("rdfsbase {}", out(reg) fsbase, options(nomem, nostack, preserves_flags)) };
        let gsbase = unsafe { msr::read(msr::IA32_KERNEL_GS_BASE) };
        UserFrame {
            r15: self.r15,
            r14: self.r14,
            r13: self.r13,
            r12: self.r12,
            bp: self.rbp,
            bx: self.rbx,
            r11: self.r11,
            r10: self.r10,
            r9: self.r9,
            r8: self.r8,
            cx: self.rcx,
            dx: self.rdx,
            si: self.rsi,
            di: self.rdi,
            ax: self.rax,
            orig_ax,
            irq_vector: 0,
            ip: ret.rip,
            flags: ret.rflags,
            sp: ret.rsp,
            fsbase,
            gsbase,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct ReturnFrame {
    pub(crate) rip: u64,
    cs: u64,
    pub(crate) rflags: u64,
    pub(crate) rsp: u64,
    ss: u64,
}

impl ReturnFrame {
    pub(crate) fn is_guest(self) -> bool {
        self.cs & 3 == 3
    }

    pub(crate) fn guest(rip: u64, rsp: u64, flags: u64) -> Self {
        Self {
            rip,
            rsp,
            // Retain the application arithmetic, debug, and access flags, but
            // never admit NT, IOPL or VM. Hardware interrupts remain enabled.
            rflags: (flags & 0x250dd5) | 0x202,
            cs: USER_CODE_SELECTOR,
            ss: USER_DATA_SELECTOR,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct InterruptFrame {
    pub(crate) gpr: GeneralRegisters,
    pub(crate) ret: ReturnFrame,
}

impl InterruptFrame {
    pub(crate) fn boot(entry: u64, stack: u64, argument: u64) -> Self {
        Self {
            gpr: GeneralRegisters {
                rdi: argument,
                ..GeneralRegisters::default()
            },
            ret: ReturnFrame::guest(entry, stack, 0),
        }
    }
}

#[repr(C)]
pub(crate) struct PageFaultFrame {
    pub(crate) gpr: GeneralRegisters,
    pub(crate) error: u64,
    pub(crate) ret: ReturnFrame,
}

const _: () = {
    assert!(size_of::<InterruptFrame>() == 20 * 8);
    assert!(core::mem::offset_of!(InterruptFrame, ret) == 15 * 8);
    assert!(core::mem::offset_of!(PageFaultFrame, ret) == 16 * 8);
};
