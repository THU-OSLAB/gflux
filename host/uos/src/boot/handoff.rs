//! Per-host-CPU control page used before Linux takes a CPU.
//!
//! The host publishes the guest CPU (logical ID) assigned to each host CPU in
//! this page. The parked ring-3 payload reports readiness through the sidecar
//! request gate and then idles until the BSP hands the CPU to Linux with a
//! notification IPI.

use core::sync::atomic::AtomicU64;

use crate::MAX_CPUS;

/// Per-host-CPU state shared with the parked ring-3 payload.
#[repr(C, align(64))]
pub(crate) struct UserControl {
    /// Guest CPU (logical ID) assigned to this host CPU.
    pub(crate) guest_cpu: AtomicU64,
}

impl UserControl {
    const fn new() -> Self {
        Self {
            guest_cpu: AtomicU64::new(0),
        }
    }
}

const _: () = assert!(core::mem::offset_of!(UserControl, guest_cpu) == 0);
const _: () = assert!(core::mem::size_of::<UserControl>() == 64);
const _: () = assert!(core::mem::align_of::<UserControl>() == 64);

#[unsafe(link_section = ".user_bss")]
pub(crate) static USER_CONTROLS: [UserControl; MAX_CPUS] = [const { UserControl::new() }; MAX_CPUS];
