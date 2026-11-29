//! Platform limits, syscall control bits, and interrupt frame layout.
include!(concat!(env!("OUT_DIR"), "/abi.rs"));

/// Four-word notification tail. Native guest restores it through its software
/// return path.
#[repr(C)]
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct SyntheticIrqFrame {
    pub irq_vector: u64,
    pub rip: u64,
    pub rflags: u64,
    pub rsp: u64,
}

/// Linux receives the notification tail on its registered IRQ stack.
#[repr(C)]
pub struct IrqNotificationFrame {
    pub frame: SyntheticIrqFrame,
}
const _: () = assert!(size_of::<IrqNotificationFrame>() == 32);

const _: () = assert!(size_of::<SyntheticIrqFrame>() == 4 * size_of::<u64>());
const _: () = assert!(core::mem::offset_of!(SyntheticIrqFrame, irq_vector) == FRAME_VECTOR_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticIrqFrame, rip) == FRAME_RIP_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticIrqFrame, rflags) == FRAME_RFLAGS_OFFSET);
const _: () = assert!(core::mem::offset_of!(SyntheticIrqFrame, rsp) == FRAME_RSP_OFFSET);
