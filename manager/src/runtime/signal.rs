//! Signals of the OCI runtime: the names `kill` accepts, the doorbell that
//! carries a signal to the guest init, and the signal descriptor an exec proxy
//! relays from. The libc calls for signals of the runtime live here.
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

use gflux_abi::linux::signal::{SIGNAL_DOORBELL, kill_signal};
use platform::AsyncFdIo;
use platform::process::ProcessIdentity;
use rustix::process::{Pid, PidfdFlags, getpid, getuid, pidfd_open};

const NAMES: [(&str, i32); 34] = [
    ("HUP", libc::SIGHUP),
    ("INT", libc::SIGINT),
    ("QUIT", libc::SIGQUIT),
    ("ILL", libc::SIGILL),
    ("TRAP", libc::SIGTRAP),
    ("ABRT", libc::SIGABRT),
    ("IOT", libc::SIGIOT),
    ("BUS", libc::SIGBUS),
    ("FPE", libc::SIGFPE),
    ("KILL", libc::SIGKILL),
    ("USR1", libc::SIGUSR1),
    ("SEGV", libc::SIGSEGV),
    ("USR2", libc::SIGUSR2),
    ("PIPE", libc::SIGPIPE),
    ("ALRM", libc::SIGALRM),
    ("TERM", libc::SIGTERM),
    ("STKFLT", libc::SIGSTKFLT),
    ("CHLD", libc::SIGCHLD),
    ("CONT", libc::SIGCONT),
    ("STOP", libc::SIGSTOP),
    ("TSTP", libc::SIGTSTP),
    ("TTIN", libc::SIGTTIN),
    ("TTOU", libc::SIGTTOU),
    ("URG", libc::SIGURG),
    ("XCPU", libc::SIGXCPU),
    ("XFSZ", libc::SIGXFSZ),
    ("VTALRM", libc::SIGVTALRM),
    ("PROF", libc::SIGPROF),
    ("WINCH", libc::SIGWINCH),
    ("IO", libc::SIGIO),
    ("POLL", libc::SIGPOLL),
    ("PWR", libc::SIGPWR),
    ("SYS", libc::SIGSYS),
    ("CLD", libc::SIGCHLD),
];

/// Parse a signal as runc does: a number, or a name with or without `SIG`,
/// including `RTMIN+n` and `RTMAX-n` in glibc numbering (SIGRTMIN is 34).
pub(super) fn parse(name: &str) -> io::Result<i32> {
    let invalid = || io::Error::other(format!("invalid signal {name:?}"));
    let short = name.strip_prefix("SIG").unwrap_or(name);
    let offset = |rest: &str, sign: char| match rest {
        "" => Ok(0),
        _ => rest
            .strip_prefix(sign)
            .and_then(|n| n.parse::<i32>().ok())
            .ok_or_else(invalid),
    };
    let signal = if let Ok(number) = short.parse::<i32>() {
        number
    } else if let Some(rest) = short.strip_prefix("RTMIN") {
        libc::SIGRTMIN() + offset(rest, '+')?
    } else if let Some(rest) = short.strip_prefix("RTMAX") {
        libc::SIGRTMAX() - offset(rest, '-')?
    } else {
        NAMES
            .iter()
            .find(|(known, _)| *known == short)
            .map(|&(_, signal)| signal)
            .ok_or_else(invalid)?
    };
    if !(1..=libc::SIGRTMAX()).contains(&signal) {
        return Err(invalid());
    }
    Ok(signal)
}

/// The queued-signal (`SI_QUEUE`) layout of the 128-byte x86-64 siginfo.
#[repr(C)]
struct QueuedSignal {
    signo: i32,
    errno: i32,
    code: i32,
    _pad: i32,
    pid: i32,
    uid: u32,
    value: usize,
    _rest: [u64; 12],
}

const _: () = assert!(size_of::<QueuedSignal>() == 128);

/// Queue `signal` for the guest init on the host process's doorbell; init
/// passes it on to the workload.
pub(super) fn forward(host: &ProcessIdentity, signal: i32) -> io::Result<()> {
    let pid = Pid::from_raw(host.pid).ok_or_else(|| io::Error::other("invalid host PID"))?;
    let pidfd = pidfd_open(pid, PidfdFlags::empty())?;
    if !host.alive()? {
        return Err(io::Error::other("container host process has exited"));
    }
    let info = QueuedSignal {
        signo: SIGNAL_DOORBELL,
        errno: 0,
        code: libc::SI_QUEUE,
        _pad: 0,
        pid: getpid().as_raw_nonzero().get(),
        uid: getuid().as_raw(),
        value: kill_signal(signal) as usize,
        _rest: [0; 12],
    };
    // SAFETY: info is a complete siginfo for this synchronous call.
    if unsafe {
        libc::syscall(
            libc::SYS_pidfd_send_signal,
            pidfd.as_raw_fd(),
            SIGNAL_DOORBELL,
            &info,
            0u32,
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// True for a signal an exec proxy relays to its guest process: every
/// catchable signal except child exits, broken pipes, synchronous faults and
/// the real-time signals glibc reserves.
fn relayed(signal: i32) -> bool {
    !matches!(
        signal,
        libc::SIGKILL
            | libc::SIGSTOP
            | libc::SIGCHLD
            | libc::SIGPIPE
            | libc::SIGSEGV
            | libc::SIGBUS
            | libc::SIGILL
            | libc::SIGFPE
            | libc::SIGTRAP
            | libc::SIGSYS
    ) && !(32..libc::SIGRTMIN()).contains(&signal)
}

/// The relayed signals, blocked in the calling single-threaded process and
/// read from a signalfd. SIGKILL cannot be relayed: it ends the proxy, and the
/// agent kills the guest process when the connection closes.
pub(super) struct Relay(AsyncFdIo);

impl Relay {
    pub(super) fn install() -> io::Result<Self> {
        // SAFETY: set is plain storage that the sigset calls initialize.
        let fd = unsafe {
            let mut set = std::mem::zeroed();
            libc::sigemptyset(&mut set);
            for signal in (1..=libc::SIGRTMAX()).filter(|&signal| relayed(signal)) {
                libc::sigaddset(&mut set, signal);
            }
            if libc::sigprocmask(libc::SIG_BLOCK, &set, std::ptr::null_mut()) != 0 {
                return Err(io::Error::last_os_error());
            }
            libc::signalfd(-1, &set, libc::SFD_CLOEXEC | libc::SFD_NONBLOCK)
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: signalfd returned a new descriptor.
        Ok(Self(AsyncFdIo::new(unsafe { OwnedFd::from_raw_fd(fd) })?))
    }

    pub(super) async fn readable(&self) -> io::Result<()> {
        self.0.readable().await
    }

    /// Take one pending signal after the descriptor is readable.
    pub(super) fn try_take(&self) -> io::Result<Option<i32>> {
        // struct signalfd_siginfo: 128 bytes, ssi_signo first.
        let mut info = [0u8; 128];
        let count = match self.0.try_read(&mut info) {
            Ok(count) => count,
            Err(error) if error.kind() == io::ErrorKind::WouldBlock => return Ok(None),
            Err(error) => return Err(error),
        };
        if count < 4 {
            return Err(io::Error::other("short signalfd read"));
        }
        Ok(Some(
            u32::from_ne_bytes(info[..4].try_into().unwrap()) as i32
        ))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_runc_signal_spellings() {
        assert_eq!(parse("TERM").unwrap(), libc::SIGTERM);
        assert_eq!(parse("SIGKILL").unwrap(), libc::SIGKILL);
        assert_eq!(parse("37").unwrap(), 37);
        assert_eq!(parse("SIGRTMIN+3").unwrap(), libc::SIGRTMIN() + 3);
        assert_eq!(parse("RTMAX-1").unwrap(), libc::SIGRTMAX() - 1);
        assert_eq!(parse("RTMIN").unwrap(), libc::SIGRTMIN());
        for bad in ["0", "65", "SIGFOO", "RTMIN-1", "RTMAX+1", ""] {
            assert!(parse(bad).is_err(), "{bad}");
        }
    }
}
