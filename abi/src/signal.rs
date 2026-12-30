//! The manager's control doorbell into the guest, its queued payload, and the
//! shared workload signal relay filter.

/// Maximum per-CPU nested host signal slots (`GFLUX_SIGNAL_STACK_SLOTS`).
pub const STACK_SLOTS: u32 = 64;

/// Queued to the host process; kept away from the signals applications use.
pub const SIGNAL_DOORBELL: i32 = 64;

/// Control operation asking the guest to signal its init process (`GFLUX_SIGNAL_CTRL_KILL`).
pub const CTRL_KILL: u32 = 1;

/// First user real-time signal under glibc NPTL (signals 32 and 33 are reserved).
pub const GLIBC_RTMIN: i32 = 34;

/// Highest valid Linux x86-64 signal number (`SIGRTMAX`).
pub const MAX_SIGNAL: i32 = 64;

// Linux x86-64 signal numbers excluded from workload forwarding/relaying.
const SIGILL: i32 = 4;
const SIGTRAP: i32 = 5;
const SIGBUS: i32 = 7;
const SIGFPE: i32 = 8;
const SIGKILL: i32 = 9;
const SIGSEGV: i32 = 11;
const SIGPIPE: i32 = 13;
const SIGCHLD: i32 = 17;
const SIGSTOP: i32 = 19;
const SIGSYS: i32 = 31;
const KERNEL_RTMIN: i32 = 32;

/// Payload asking the guest to send `signal` to its init process.
pub const fn kill_signal(signal: i32) -> u32 {
    CTRL_KILL | ((signal as u32 & 0xff) << 8)
}

/// True if `signal` should be relayed between the manager, exec proxy, and
/// guest init: every valid Linux x86-64 signal (`1..=64`) except uncatchable
/// signals (`SIGKILL`, `SIGSTOP`), signals init/proxy keep for themselves
/// (`SIGCHLD`, `SIGPIPE`, synchronous faults), and glibc's reserved real-time
/// signals (`32..34`).
pub const fn is_relayed(signal: i32) -> bool {
    if signal < 1 || signal > MAX_SIGNAL {
        return false;
    }
    if signal >= KERNEL_RTMIN && signal < GLIBC_RTMIN {
        return false;
    }
    !matches!(
        signal,
        SIGKILL
            | SIGSTOP
            | SIGCHLD
            | SIGPIPE
            | SIGSEGV
            | SIGBUS
            | SIGILL
            | SIGFPE
            | SIGTRAP
            | SIGSYS
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn relays_only_catchable_application_signals() {
        let excluded = [
            -1, 0, SIGILL, SIGTRAP, SIGBUS, SIGFPE, SIGKILL, SIGSEGV, SIGPIPE, SIGCHLD, SIGSTOP,
            SIGSYS, 32, 33, 65,
        ];
        for signal in excluded {
            assert!(!is_relayed(signal), "signal {signal} must not be relayed");
        }

        // SIGHUP(1), SIGINT(2), SIGQUIT(3), SIGABRT(6), SIGUSR1(10), SIGUSR2(12),
        // SIGALRM(14), SIGTERM(15), SIGCONT(18), SIGWINCH(28), and SIGRTMIN..=SIGRTMAX.
        for signal in [1, 2, 3, 6, 10, 12, 14, 15, 18, 28] {
            assert!(is_relayed(signal), "signal {signal} must be relayed");
        }
        for signal in GLIBC_RTMIN..=MAX_SIGNAL {
            assert!(is_relayed(signal), "RT signal {signal} must be relayed");
        }
    }
}
