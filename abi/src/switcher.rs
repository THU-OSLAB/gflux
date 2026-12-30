//! Linux switcher state page shared by the guest kernel and host module.

/// Enter the application recorded in the state page.
pub const HYPERCALL_RUN: u64 = 0x6766_0000;

/// The application executed SYSCALL; `frame.ax` holds the number.
pub const EXIT_SYSCALL: u64 = 1;
/// The application raised `vector` with `error_code`; `address` is CR2.
pub const EXIT_EXCEPTION: u64 = 2;
/// Guest events are pending; `frame` holds the interrupted application.
pub const EXIT_EVENT: u64 = 3;

/// Maximum PTE operations carried in one [`RunPublish`] batch (`GFLUX_PTE_MAX_ENTRIES`).
pub const PTE_MAX_ENTRIES: usize = 16;

/// Wire layout of `struct gflux_pte_op` in `gflux/mmap.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteOp {
    pub va: u64,
    pub nr: u64,
    pub hva: u64,
    pub epoch: u64,
    pub prot: u32,
    pub kind: u32,
    pub status: i32,
    pub pad: u32,
}

/// The guest submits entries at one epoch; RUN clears `count` and sets `retry` bits.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct RunPublish {
    pub epoch: u64,
    pub aspace_id: u32,
    pub count: u32,
    pub retry: u32,
    pub entries: [PteOp; PTE_MAX_ENTRIES],
}

/// Saved application registers, in guest `pt_regs` order, followed by the application GS base.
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
    pub ip: u64,
    pub flags: u64,
    pub sp: u64,
    pub gsbase: u64,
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
    pub root_id: u32,
    pub publish: RunPublish,
}

const _: () = {
    assert!(size_of::<PteOp>() == 48);
    assert!(size_of::<UserFrame>() == 160);
    assert!(size_of::<RunPublish>() == 792);
    assert!(core::mem::offset_of!(RunPublish, count) == 12);
    assert!(core::mem::offset_of!(ThreadState, publish) == 240);
    assert!(size_of::<ThreadState>() == 1032);
};
