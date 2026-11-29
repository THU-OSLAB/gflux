//! Parked ring-3 context and the control page used before Linux takes a CPU.
//!
//! The host publishes each CPU's notification state and handler stack in the
//! control page. The parked payload registers those handlers with the
//! `CpuRegister` gate, reports readiness through the sidecar request gate, and
//! then idles until the BSP hands the CPU to Linux with a notification IPI.

use crate::MAX_CPUS;
use crate::cpu::notify::NotifyState;
use core::sync::atomic::AtomicU64;

/// Per-host-CPU state shared with the parked ring-3 payload.
#[repr(C, align(64))]
pub(crate) struct UserControl {
    /// Pointer to this CPU's [`NotifyState`].
    pub(crate) notify_state: AtomicU64,
    /// Top of the interrupt-handler stack handed to the host gates.
    pub(crate) handler_stack: AtomicU64,
    /// Guest CPU (logical ID) assigned to this host CPU.
    pub(crate) guest_cpu: AtomicU64,
}

impl UserControl {
    const fn new() -> Self {
        Self {
            notify_state: AtomicU64::new(0),
            handler_stack: AtomicU64::new(0),
            guest_cpu: AtomicU64::new(0),
        }
    }
}

const _: () = assert!(core::mem::offset_of!(UserControl, notify_state) == 0);
const _: () = assert!(core::mem::offset_of!(UserControl, handler_stack) == 8);
const _: () = assert!(core::mem::offset_of!(UserControl, guest_cpu) == 16);
const _: () = assert!(core::mem::size_of::<UserControl>() == 64);
const _: () = assert!(core::mem::align_of::<UserControl>() == 64);

#[unsafe(link_section = ".user_bss")]
pub(crate) static USER_CONTROLS: [UserControl; MAX_CPUS] = [const { UserControl::new() }; MAX_CPUS];

/// Notification state published to the host for the parked context.
#[unsafe(link_section = ".user_bss")]
pub(crate) static USER_NOTIFICATIONS: [NotifyState; MAX_CPUS] =
    [const { NotifyState::new() }; MAX_CPUS];
