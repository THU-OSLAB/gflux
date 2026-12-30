//! Child processes, identity and signal delivery.
use std::fs;
use std::io;
use std::mem::size_of;
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::process::CommandExt;
use std::process::{Child, Command, ExitStatus, id};
use std::time::{Duration, Instant};

use rustix::event::{PollFd, PollFlags, Timespec, poll};
use rustix::io::Errno;
pub(crate) use rustix::process::Signal;
use rustix::process::{
    Pid, PidfdFlags, getpid, getppid, getuid, kill_process, kill_process_group, pidfd_open,
    pidfd_send_signal, set_parent_process_death_signal, setpgid,
};
use serde::{Deserialize, Serialize};
use tokio::signal::unix::{Signal as TokioSignal, SignalKind, signal as unix_signal};
use tokio::time::timeout;

use crate::platform::fd::AsyncFdIo;

/// Async host control signals and terminal resize notifications.
pub(crate) struct Signals {
    terminate: TokioSignal,
    interrupt: TokioSignal,
    hangup: TokioSignal,
    resize: TokioSignal,
}

impl Signals {
    /// Register control signal streams; must be called inside a Tokio runtime.
    pub(crate) fn new() -> io::Result<Self> {
        Ok(Self {
            terminate: unix_signal(SignalKind::terminate())?,
            interrupt: unix_signal(SignalKind::interrupt())?,
            hangup: unix_signal(SignalKind::hangup())?,
            resize: unix_signal(SignalKind::window_change())?,
        })
    }

    /// Wait for the next control signal or terminal resize.
    pub(crate) async fn next(&mut self) -> io::Result<Signal> {
        tokio::select! {
            _ = self.terminate.recv() => Ok(Signal::TERM),
            _ = self.interrupt.recv() => Ok(Signal::INT),
            _ = self.hangup.recv() => Ok(Signal::HUP),
            _ = self.resize.recv() => Ok(Signal::WINCH),
        }
    }
}

/// Bind a host process child to its parent via `PR_SET_PDEATHSIG` (with a
/// post-prctl `getppid` check to close the fork race) and optionally place it
/// in its own process group.
fn own(command: &mut Command, process_group: bool, parent_death_signal: Signal) {
    let parent = id() as i32;
    let hook = move || -> io::Result<()> {
        if process_group {
            setpgid(None, None)?;
        }
        set_parent_process_death_signal(Some(parent_death_signal))?;
        if getppid().map(Pid::as_raw_pid) != Some(parent) {
            return Err(io::Error::from_raw_os_error(libc::ECHILD));
        }
        Ok(())
    };
    // SAFETY: the pre-exec hook executes only async-signal-safe syscalls.
    unsafe {
        command.pre_exec(hook);
    }
}

/// Owned child process whose process group is terminated and reaped on drop.
pub(crate) struct OwnedChild {
    child: Child,
    status: Option<ExitStatus>,
    process_group: bool,
}

impl OwnedChild {
    /// Spawn a host process child with `SIGTERM` parent-death notification.
    pub(crate) fn spawn(command: &mut Command, process_group: bool) -> io::Result<Self> {
        Self::spawn_with_parent_signal(command, process_group, Signal::TERM)
    }

    /// Spawn a container host process with `SIGKILL` parent-death notification.
    ///
    /// The host process runs the guest kernel and container workload, and its
    /// parent is the OCI supervisor. The shim stops a container by SIGKILLing
    /// that supervisor, so the host process must die with its parent; a
    /// detached host process would keep the workload alive past deletion.
    pub(crate) fn spawn_container(command: &mut Command) -> io::Result<Self> {
        Self::spawn_with_parent_signal(command, true, Signal::KILL)
    }

    fn spawn_with_parent_signal(
        command: &mut Command,
        process_group: bool,
        signal: Signal,
    ) -> io::Result<Self> {
        own(command, process_group, signal);
        Ok(Self {
            child: command.spawn()?,
            status: None,
            process_group,
        })
    }

    pub(crate) fn id(&self) -> u32 {
        self.child.id()
    }

    #[cfg(test)]
    pub(crate) fn try_wait(&mut self) -> io::Result<Option<ExitStatus>> {
        if self.status.is_none() {
            self.status = self.child.try_wait()?;
        }
        Ok(self.status)
    }

    fn send_signal(&self, signal: Signal) {
        let Some(pid) = Pid::from_raw(self.child.id() as i32) else {
            return;
        };
        let _ = if self.process_group {
            kill_process_group(pid, signal)
        } else {
            kill_process(pid, signal)
        };
    }

    /// Stop the process group before Drop: SIGTERM, then SIGKILL after two seconds.
    fn terminate_blocking(&mut self) {
        if self.status.is_some() {
            return;
        }
        self.send_signal(Signal::TERM);
        if !wait_pidfd(self.child.id() as i32, Some(Duration::from_secs(2))).unwrap_or(false) {
            self.send_signal(Signal::KILL);
        }
        self.status = self.child.wait().ok();
    }

    /// Wait until the child exits without polling.
    pub(crate) async fn wait_exit(&mut self) -> io::Result<ExitStatus> {
        if let Some(status) = self.status {
            return Ok(status);
        }
        if let Some(status) = self.child.try_wait()? {
            self.status = Some(status);
            return Ok(status);
        }
        if let Some(pidfd) = open_pidfd(self.child.id() as i32)? {
            pidfd.readable().await?;
        }
        let status = self.child.wait()?;
        self.status = Some(status);
        Ok(status)
    }

    /// Stop the process group: SIGTERM, then SIGKILL after two seconds.
    pub(crate) async fn stop(&mut self) {
        if self.status.is_some() {
            return;
        }
        self.send_signal(Signal::TERM);
        if !matches!(
            timeout(Duration::from_secs(2), self.wait_exit()).await,
            Ok(Ok(_))
        ) {
            self.send_signal(Signal::KILL);
            self.status = self.child.wait().ok();
        }
    }
}

impl Drop for OwnedChild {
    fn drop(&mut self) {
        self.terminate_blocking();
    }
}

/// Open a pidfd registered with Tokio; None when the process is gone.
fn open_pidfd(pid: i32) -> io::Result<Option<AsyncFdIo>> {
    let pid = Pid::from_raw(pid).ok_or_else(|| io::Error::other("invalid process PID"))?;
    match pidfd_open(pid, PidfdFlags::NONBLOCK) {
        Ok(fd) => Ok(Some(AsyncFdIo::new(fd)?)),
        Err(Errno::SRCH) => Ok(None),
        Err(error) => Err(error.into()),
    }
}

/// Generation-pinned process identity `(pid, start_ticks)` preventing PID reuse races.
#[derive(Clone, Debug, Deserialize, Serialize, PartialEq, Eq)]
pub(crate) struct ProcessIdentity {
    pub(crate) pid: i32,
    /// Start time in clock ticks since boot, from Linux procfs.
    pub(crate) start_ticks: u64,
}

fn stat(pid: i32) -> io::Result<(bool, u64)> {
    let data = fs::read_to_string(format!("/proc/{pid}/stat"))?;
    let mut fields = data
        .rsplit_once(')')
        .ok_or_else(|| io::Error::other("invalid process stat"))?
        .1
        .split_whitespace();
    let alive = !matches!(fields.next(), Some("Z" | "X") | None);
    let ticks = fields
        .nth(18)
        .and_then(|v| v.parse().ok())
        .ok_or_else(|| io::Error::other("missing process start time"))?;
    Ok((alive, ticks))
}

impl ProcessIdentity {
    /// Capture a PID while its original process is still owned by the caller.
    pub(crate) fn capture(pid: i32) -> io::Result<Self> {
        Ok(Self {
            pid,
            start_ticks: stat(pid)?.1,
        })
    }

    /// Return the leader's liveness only for this generation. A task may
    /// disappear between opening its procfs file and reading the contents.
    fn leader(&self) -> io::Result<Option<bool>> {
        match stat(self.pid) {
            Ok((up, ticks)) => Ok((ticks == self.start_ticks).then_some(up)),
            Err(e) if matches!(e.raw_os_error(), Some(libc::ENOENT | libc::ESRCH)) => Ok(None),
            Err(e) => Err(e),
        }
    }

    /// Wait for the entire thread group. A zombie leader may still have
    /// host threads running in the container cgroup.
    pub(crate) async fn wait_exit(&self) -> io::Result<()> {
        let Some(pidfd) = open_pidfd(self.pid)? else {
            return Ok(());
        };
        // Check the generation after pinning the PID, including zombies.
        if self.leader()?.is_some() {
            pidfd.readable().await?;
        }
        Ok(())
    }

    /// Wait up to `limit` for the captured thread group to exit.
    pub(crate) async fn wait_for_exit(&self, limit: Duration) -> io::Result<()> {
        match timeout(limit, self.wait_exit()).await {
            Ok(result) => result,
            Err(_) => Err(io::Error::other("process did not stop")),
        }
    }

    /// True while the original process is live and has not become a zombie.
    pub(crate) fn alive(&self) -> io::Result<bool> {
        Ok(self.leader()? == Some(true))
    }

    /// Send `signal` to the captured process after verifying the pidfd identity.
    pub(crate) fn signal(&self, signal: i32) -> io::Result<()> {
        self.send(
            signal,
            None,
            "invalid process PID",
            "container process has exited",
        )
    }

    /// Queue `signal` carrying `value` for the captured process after
    /// verifying the pidfd identity.
    pub(crate) fn signal_queued(&self, signal: i32, value: usize) -> io::Result<()> {
        self.send(
            signal,
            Some(value),
            "invalid host PID",
            "container host process has exited",
        )
    }

    fn send(
        &self,
        signal: i32,
        value: Option<usize>,
        invalid_pid: &'static str,
        exited: &'static str,
    ) -> io::Result<()> {
        let pid = Pid::from_raw(self.pid).ok_or_else(|| io::Error::other(invalid_pid))?;
        let fd = pidfd_open(pid, PidfdFlags::NONBLOCK)?;
        if !self.alive()? {
            return Err(io::Error::other(exited));
        }
        send_pidfd_signal(&fd, signal, value)
    }
}

/// Queue `signal` carrying `value` for `pid` through a pidfd.
pub(crate) fn queue_signal(pid: i32, signal: i32, value: usize) -> io::Result<()> {
    let pid = Pid::from_raw(pid).ok_or_else(|| io::Error::other("invalid process PID"))?;
    let fd = pidfd_open(pid, PidfdFlags::NONBLOCK)?;
    send_pidfd_signal(&fd, signal, Some(value))
}

fn parse_signal(signal: i32) -> io::Result<Signal> {
    if let Some(named) = Signal::from_named_raw(signal) {
        return Ok(named);
    }
    if (libc::SIGRTMIN()..=libc::SIGRTMAX()).contains(&signal) {
        // SAFETY: `signal` is within the valid, non-zero real-time range
        // outside libc-reserved internal signals.
        return Ok(unsafe { Signal::from_raw_unchecked(signal) });
    }
    Err(io::Error::new(
        io::ErrorKind::InvalidInput,
        format!("invalid signal {signal}"),
    ))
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

/// Send `signal` through `pidfd`, queueing `value` as an `SI_QUEUE` payload
/// when present.
fn send_pidfd_signal(pidfd: &OwnedFd, signal: i32, value: Option<usize>) -> io::Result<()> {
    let signal = parse_signal(signal)?;
    match value {
        None => {
            pidfd_send_signal(pidfd, signal)?;
        }
        Some(value) => {
            let signo = signal.as_raw();
            let info = QueuedSignal {
                signo,
                errno: 0,
                code: libc::SI_QUEUE,
                _pad: 0,
                pid: getpid().as_raw_nonzero().get(),
                uid: getuid().as_raw(),
                value,
                _rest: [0; 12],
            };
            // SAFETY: `pidfd` is open and `info` is a 128-byte `siginfo_t` layout.
            if unsafe {
                libc::syscall(
                    libc::SYS_pidfd_send_signal,
                    pidfd.as_raw_fd(),
                    signo,
                    &info,
                    0u32,
                )
            } < 0
            {
                return Err(io::Error::last_os_error());
            }
        }
    }
    Ok(())
}

/// Block until the process exits or the timeout elapses; true when it exited.
fn wait_pidfd(pid: i32, timeout: Option<Duration>) -> io::Result<bool> {
    let pid = Pid::from_raw(pid).ok_or_else(|| io::Error::other("invalid process PID"))?;
    let fd = match pidfd_open(pid, PidfdFlags::NONBLOCK) {
        Ok(fd) => fd,
        Err(Errno::SRCH) => return Ok(true),
        Err(e) => return Err(e.into()),
    };
    let deadline = timeout.map(|timeout| Instant::now() + timeout);
    let mut fds = [PollFd::new(&fd, PollFlags::IN)];
    loop {
        let timespec = match deadline {
            None => None,
            Some(deadline) => {
                let left = deadline.saturating_duration_since(Instant::now());
                Some(Timespec {
                    tv_sec: left.as_secs().min(i64::MAX as u64) as i64,
                    tv_nsec: left.subsec_nanos().into(),
                })
            }
        };
        match poll(&mut fds, timespec.as_ref()) {
            Ok(0) => return Ok(false),
            Ok(_) => return Ok(true),
            Err(Errno::INTR) => continue,
            Err(e) => return Err(e.into()),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test(flavor = "current_thread")]
    async fn stops_and_reaps_owned_child() {
        let mut command = Command::new("sleep");
        command.arg("30");
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        child.stop().await;
        assert!(child.try_wait().unwrap().is_some());
        child.stop().await; // cached status, never signals a potentially reused PID
    }

    #[tokio::test(flavor = "current_thread")]
    async fn preserves_exit_status() {
        let mut command = Command::new("sh");
        command.args(["-c", "exit 7"]);
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        let status = child.wait_exit().await.unwrap();
        assert_eq!(status.code(), Some(7));
    }

    #[test]
    fn parse_signal_validates_raw_signal_numbers() {
        assert_eq!(parse_signal(libc::SIGTERM).unwrap(), Signal::TERM);
        assert_eq!(
            parse_signal(libc::SIGRTMAX()).unwrap().as_raw(),
            libc::SIGRTMAX()
        );
        for bad in [0, -1, libc::SIGRTMAX() + 1] {
            let err = parse_signal(bad).unwrap_err();
            assert_eq!(err.kind(), io::ErrorKind::InvalidInput);
        }
    }
}
