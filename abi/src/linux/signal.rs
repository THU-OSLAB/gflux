//! Signal numbers and queued control payloads for host threads.
use core::ffi::c_int;

pub const STACK_SLOTS: usize = 64;
pub const THREAD_IRQ_SIGNAL: i32 = 62;
pub const EVENT_THREAD_IRQ: c_int = -1;
pub const EVENT_TIMER: c_int = 0;
pub const SIGNAL_DOORBELL: i32 = 64;
pub const fn kill_signal(signal: i32) -> u32 {
    1 | ((signal as u32 & 0xff) << 8)
}
