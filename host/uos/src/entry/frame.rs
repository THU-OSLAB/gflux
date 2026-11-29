//! Register records in the x86 interrupt/syscall assembly layout.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct InterruptFrame {
    // Field order must match the push sequence in GFLUX_INTERRUPT_ENTRY.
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
    pub(crate) rip: u64,
    pub(crate) cs: u64,
    pub(crate) rflags: u64,
    pub(crate) rsp: u64,
    pub(crate) ss: u64,
}

impl InterruptFrame {
    pub(crate) fn boot(entry: u64, stack: u64, argument: u64) -> Self {
        Self {
            rip: entry,
            rsp: stack,
            rdi: argument,
            rflags: 0x202,
            cs: crate::cpu::gdt::USER_CODE_SELECTOR,
            ss: crate::cpu::gdt::USER_DATA_SELECTOR,
            ..Self::default()
        }
    }

    pub(crate) fn instruction_pointer(&self) -> u64 {
        self.rip
    }

    pub(crate) fn restore_context(&mut self, target: &gflux_abi::uos::return_path::ReturnContext) {
        // Both representations start with the same 15 GPRs.
        unsafe {
            core::ptr::copy_nonoverlapping(
                target.gprs.as_ptr(),
                core::ptr::from_mut(self).cast::<u64>(),
                15,
            )
        };
        self.rip = target.ip;
        self.rsp = target.sp;
        self.rflags = target.flags | 0x202;
        self.cs = crate::cpu::gdt::USER_CODE_SELECTOR;
        self.ss = crate::cpu::gdt::USER_DATA_SELECTOR;
    }
}

#[repr(C)]
pub struct PageFaultFrame {
    // #PF inserts its error code between saved GPRs and the hardware frame.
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
    pub(crate) error: u64,
    pub(crate) rip: u64,
    pub(crate) cs: u64,
    pub(crate) rflags: u64,
    pub(crate) rsp: u64,
    pub(crate) ss: u64,
}
