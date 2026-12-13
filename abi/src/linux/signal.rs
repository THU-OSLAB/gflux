//! The manager's control doorbell into the guest and its queued payload.

/// Queued to the host process; kept away from the signals applications use.
pub const SIGNAL_DOORBELL: i32 = 64;

/// Payload asking the guest to send `signal` to its init process.
pub const fn kill_signal(signal: i32) -> u32 {
    1 | ((signal as u32 & 0xff) << 8)
}
