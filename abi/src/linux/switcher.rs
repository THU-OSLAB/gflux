//! Linux switcher state page shared by the guest kernel and host module.

use super::mmap::{PTE_MAX_ENTRIES, PtePublishEntry};

/// Maximum number of base pages in one RUN publication entry.
pub const RUN_PUBLISH_MAX_PAGES: u32 = 16;

/// The guest submits entries at one epoch; RUN clears `count` and sets `retry` bits.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct RunPublish {
    pub epoch: u64,
    pub aspace_id: u32,
    pub count: u32,
    pub retry: u32,
    pub pad: u32,
    pub entries: [PtePublishEntry; PTE_MAX_ENTRIES],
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
    pub fsbase: u64,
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
    pub kernel_fsbase: u64,
    pub kernel_gsbase: u64,
    pub publish: RunPublish,
}

const _: () = {
    assert!(size_of::<RunPublish>() == 408);
    assert!(core::mem::offset_of!(RunPublish, count) == 12);
    assert!(core::mem::offset_of!(ThreadState, publish) == 256);
    assert!(size_of::<ThreadState>() == 664);
};
