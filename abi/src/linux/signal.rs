//! Signal numbers and queued control payloads for host threads.

pub const STACK_SLOTS: usize = 64;
pub const SIGNAL_DOORBELL: i32 = 64;
pub const fn kill_signal(signal: i32) -> u32 {
    1 | ((signal as u32 & 0xff) << 8)
}
