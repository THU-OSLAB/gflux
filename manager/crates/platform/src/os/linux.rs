use std::fs;
use std::io;
use std::mem::size_of;
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::process::CommandExt;
use std::process::{Child, Command, ExitStatus, id};
use std::time::{Duration, Instant};

use rustix::event::{PollFd, PollFlags, Timespec, poll};
use rustix::io::Errno;
use rustix::process::{
    Pid, PidfdFlags, Signal, getpid, getppid, getuid, kill_process, kill_process_group, pidfd_open,
    pidfd_send_signal, set_parent_process_death_signal, setpgid,
};
use rustix::thread::{CpuSet, sched_setaffinity};
use serde::{Deserialize, Serialize};
use tokio::signal::unix::{Signal as TokioSignal, SignalKind, signal as unix_signal};
use tokio::time::timeout;

use crate::fd::AsyncFdIo;

/// Pin a thread to one host CPU.
pub fn pin_thread(tid: u32, cpu: usize) -> io::Result<()> {
    if cpu >= CpuSet::MAX_CPU || tid > i32::MAX as u32 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "CPU or thread ID exceeds Linux affinity capacity",
        ));
    }
    let mut set = CpuSet::new();
    set.set(cpu);
    let pid = match tid {
        0 => None,
        tid => Some(
            Pid::from_raw(tid as i32)
                .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "invalid thread ID"))?,
        ),
    };
    Ok(sched_setaffinity(pid, &set)?)
}

/// Async host control signals and terminal resize notifications.
pub struct Signals {
    terminate: TokioSignal,
    interrupt: TokioSignal,
    hangup: TokioSignal,
    resize: TokioSignal,
}

impl Signals {
    /// Register control signal streams; must be called inside a Tokio runtime.
    pub fn new() -> io::Result<Self> {
        Ok(Self {
            terminate: unix_signal(SignalKind::terminate())?,
            interrupt: unix_signal(SignalKind::interrupt())?,
            hangup: unix_signal(SignalKind::hangup())?,
            resize: unix_signal(SignalKind::window_change())?,
        })
    }

    /// Wait for the next control signal or terminal resize.
    pub async fn next(&mut self) -> io::Result<Signal> {
        tokio::select! {
            _ = self.terminate.recv() => Ok(Signal::TERM),
            _ = self.interrupt.recv() => Ok(Signal::INT),
            _ = self.hangup.recv() => Ok(Signal::HUP),
            _ = self.resize.recv() => Ok(Signal::WINCH),
        }
    }
}

/// Host processes and bridged OCI terminal VMs get private process groups. Raw
/// bring-up VMs may retain the foreground group for direct stdio. Both get a
/// parent-death signal and a post-prctl check.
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
    // SAFETY: the hook runs in the forked child before exec and performs only
    // async-signal-safe rustix syscalls.
    unsafe {
        command.pre_exec(hook);
    }
}

pub struct OwnedChild {
    child: Child,
    status: Option<ExitStatus>,
    process_group: bool,
}

impl OwnedChild {
    pub fn spawn(command: &mut Command, process_group: bool) -> io::Result<Self> {
        Self::spawn_with_parent_signal(command, process_group, Signal::TERM)
    }

    /// The Linux host process runs the guest kernel and the container
    /// workload, and its parent is the OCI supervisor. The shim stops a
    /// container by SIGKILLing that supervisor and then waiting for the init
    /// exit, so the host process must die with its parent; a detached host
    /// process would keep the workload alive and the delete path could never
    /// reap it. The supervisor itself is spawned without a parent-death signal
    /// because it outlives the short-lived `create` command.
    pub fn spawn_container(command: &mut Command) -> io::Result<Self> {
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

    pub fn id(&self) -> u32 {
        self.child.id()
    }

    pub fn try_wait(&mut self) -> io::Result<Option<ExitStatus>> {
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
    pub async fn wait_exit(&mut self) -> io::Result<ExitStatus> {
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
    pub async fn stop(&mut self) {
        if self.status.is_some() {
            return;
        }
        self.send_signal(Signal::TERM);
        if timeout(Duration::from_secs(2), self.wait_exit())
            .await
            .is_err()
        {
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
}

/// Open a pidfd registered with Tokio; None when the process is gone.
fn open_pidfd(pid: i32) -> io::Result<Option<AsyncFdIo>> {
    let pid = Pid::from_raw(pid).ok_or_else(|| io::Error::other("invalid process PID"))?;
    match pidfd_open(pid, PidfdFlags::empty()) {
        Ok(fd) => Ok(Some(AsyncFdIo::new(fd)?)),
        Err(Errno::SRCH) => Ok(None),
        Err(error) => Err(error.into()),
    }
}

#[derive(Deserialize, Serialize)]
pub struct ProcessIdentity {
    pub pid: i32,
    start_ticks: u64,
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
    pub fn capture(pid: i32) -> io::Result<Self> {
        Ok(Self {
            pid,
            start_ticks: stat(pid)?.1,
        })
    }

    /// Wait until the captured process is gone, driven by its pidfd.
    pub async fn wait_exit(&self) -> io::Result<()> {
        if !self.alive()? {
            return Ok(());
        }
        let Some(pidfd) = open_pidfd(self.pid)? else {
            return Ok(());
        };
        // The pid may have been reused between alive() and pidfd_open().
        if !self.alive()? {
            return Ok(());
        }
        pidfd.readable().await?;
        Ok(())
    }

    pub async fn wait_for_exit(&self, limit: Duration) -> io::Result<()> {
        match timeout(limit, self.wait_exit()).await {
            Ok(result) => result,
            Err(_) => Err(io::Error::other("process did not stop")),
        }
    }

    /// True while the original process is live and has not become a zombie.
    pub fn alive(&self) -> io::Result<bool> {
        match stat(self.pid) {
            Ok((up, n)) => Ok(up && n == self.start_ticks),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(false),
            Err(e) => Err(e),
        }
    }
    /// Send to the captured process after verifying the pidfd identity.
    pub fn signal(&self, signal: i32) -> io::Result<()> {
        self.send(
            signal,
            None,
            "invalid process PID",
            "container process has exited",
        )
    }

    /// Queue `signal` carrying `value` for the captured process after
    /// verifying the pidfd identity.
    pub fn signal_queued(&self, signal: i32, value: usize) -> io::Result<()> {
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
        let fd = pidfd_open(pid, PidfdFlags::empty())?;
        if !self.alive()? {
            return Err(io::Error::other(exited));
        }
        send_pidfd_signal(&fd, signal, value)
    }
}

/// Queue `signal` carrying `value` for `pid` through a pidfd.
pub fn queue_signal(pid: i32, signal: i32, value: usize) -> io::Result<()> {
    let pid = Pid::from_raw(pid).ok_or_else(|| io::Error::other("invalid process PID"))?;
    let fd = pidfd_open(pid, PidfdFlags::empty())?;
    send_pidfd_signal(&fd, signal, Some(value))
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
    match value {
        None => {
            // SAFETY: callers pass a nonzero signal number from the runtime's
            // parsed signal table or a named signal constant.
            let signal = unsafe { Signal::from_raw_unchecked(signal) };
            pidfd_send_signal(pidfd, signal)?;
        }
        Some(value) => {
            let info = QueuedSignal {
                signo: signal,
                errno: 0,
                code: libc::SI_QUEUE,
                _pad: 0,
                pid: getpid().as_raw_nonzero().get(),
                uid: getuid().as_raw(),
                value,
                _rest: [0; 12],
            };
            // SAFETY: `info` is a complete x86-64 siginfo with the queued
            // layout, and pidfd_send_signal only reads it during this call.
            if unsafe {
                libc::syscall(
                    libc::SYS_pidfd_send_signal,
                    pidfd.as_raw_fd(),
                    signal,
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
    let fd = match pidfd_open(pid, PidfdFlags::empty()) {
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
