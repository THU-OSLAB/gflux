//! Linux switcher state page shared by the guest kernel and host module.

use super::mmap::{PTE_MAX_ENTRIES, PteOp};

/// Maximum number of base pages in one RUN publication entry.
pub const RUN_PUBLISH_MAX_PAGES: u32 = 16;

/// Enter the application recorded in the state page.
pub const HYPERCALL_RUN: u64 = 0x6766_0000;
/// Resume the guest kernel context captured by [`EXIT_KERNEL_EXCEPTION`].
pub const HYPERCALL_KERNEL_RET: u64 = 0x6766_0001;
/// Return to the host process for shutdown on its own page table.
pub const HYPERCALL_LEAVE: u64 = 0x6766_0002;
/// Switch guest roots or delegate a cache miss to the host bind ioctl.
pub const HYPERCALL_BIND: u64 = 0x6766_0003;
/// Revoke a local range, or return -EAGAIN before changing any mapping.
pub const HYPERCALL_REVOKE: u64 = 0x6766_0004;

/// Guest kernel code segment selector at CPL2.
pub const RING2_CS: u64 = 0x92;
/// Guest kernel data/stack segment selector at CPL2.
pub const RING2_DS: u64 = 0x9a;

/// The application executed SYSCALL; `frame.ax` holds the number.
pub const EXIT_SYSCALL: u64 = 1;
/// The application raised `vector` with `error_code`; `address` is CR2.
pub const EXIT_EXCEPTION: u64 = 2;
/// Guest events are pending; `frame` holds the interrupted application.
pub const EXIT_EVENT: u64 = 3;
/// The guest kernel itself trapped; resume with [`HYPERCALL_KERNEL_RET`].
pub const EXIT_KERNEL_EXCEPTION: u64 = 4;

/// Bit 1 of the pending word.
pub const IRQ_VECTOR_TIMER: u64 = 1;
/// Bit 2 of the pending word.
pub const IRQ_VECTOR_SIGNAL: u64 = 2;
/// Bit 3 and above are IPIs.
pub const IRQ_VECTOR_IPI: u64 = 3;

/// The guest submits entries at one epoch; RUN clears `count` and sets `retry` bits.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct RunPublish {
    pub epoch: u64,
    pub aspace_id: u32,
    pub count: u32,
    pub retry: u32,
    /// A CPL2 return must enter RUN to select the application root.
    pub switch_root: u32,
    pub entries: [PteOp; PTE_MAX_ENTRIES],
}

/// Saved application registers, in guest `pt_regs` order, followed by TLS bases.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct UserFrame {
    pub r15: u64,
    pub r14: u64,
    pub r13: u64,
    pub r12: u64,
    pub bp: u64,
    pub bx: u64,
    pub r11: u64,
    pub r10: u64,
    pub r9: u64,
    pub r8: u64,
    pub cx: u64,
    pub dx: u64,
    pub si: u64,
    pub di: u64,
    pub ax: u64,
    pub orig_ax: u64,
    pub irq_vector: u64,
    pub ip: u64,
    pub flags: u64,
    pub sp: u64,
    pub gsbase: u64,
}

/// Interrupted guest kernel state, separate from the application frame.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct KernelFault {
    pub entry: u64,
    pub exit: u64,
    pub vector: u64,
    pub error: u64,
    pub address: u64,
    pub frame: UserFrame,
}

/// Layout of the state at the start of each registered thread page.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct ThreadState {
    pub frame: UserFrame,
    pub exit: u64,
    pub vector: u64,
    pub error_code: u64,
    pub address: u64,
    pub pending: u64,
    pub cpu: u64,
    pub kernel_entry: u64,
    pub kernel_sp: u64,
    pub kernel_gsbase: u64,
    pub publish: RunPublish,
    /// Owned by the guest: nonzero while the application runs.
    pub in_app: u64,
    pub host_entry: u64,
    pub host_sp: u64,
    pub fault: KernelFault,
}

const _: () = {
    assert!(size_of::<RunPublish>() == 792);
    assert!(core::mem::offset_of!(RunPublish, count) == 12);
    assert!(core::mem::offset_of!(ThreadState, publish) == 240);
    assert!(core::mem::offset_of!(ThreadState, in_app) == 1032);
    assert!(size_of::<ThreadState>() == 1264);
};
