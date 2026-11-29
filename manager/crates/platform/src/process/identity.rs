//! Linux process identity for lifecycle records shared by separate CLI invocations.
use serde::{Deserialize, Serialize};
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::time::{Duration, Instant};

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

    pub fn wait_for_exit(&self, timeout: Duration) -> io::Result<()> {
        let until = Instant::now() + timeout;
        while self.alive()? {
            if Instant::now() >= until {
                return Err(io::Error::other("process did not stop"));
            }
            std::thread::sleep(Duration::from_millis(10));
        }
        Ok(())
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
        let raw = unsafe { libc::syscall(libc::SYS_pidfd_open, self.pid, 0) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: pidfd_open returned a new descriptor for this process.
        let fd = unsafe { OwnedFd::from_raw_fd(raw as i32) };
        if !self.alive()? {
            return Err(io::Error::other("container process has exited"));
        }
        if unsafe {
            libc::syscall(
                libc::SYS_pidfd_send_signal,
                fd.as_raw_fd(),
                signal,
                std::ptr::null::<libc::siginfo_t>(),
                0,
            )
        } < 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}
