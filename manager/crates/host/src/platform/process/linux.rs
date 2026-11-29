//! Process ownership shared by the VM and its storage backends.
use std::io;
use std::os::unix::process::CommandExt;
use std::process::{Child, Command, ExitStatus};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::thread;
use std::time::{Duration, Instant};

static STOP_SIGNAL: AtomicI32 = AtomicI32::new(0);
static RESIZED: AtomicBool = AtomicBool::new(false);

extern "C" fn stop_signal(signal: i32) {
    if signal == libc::SIGWINCH {
        RESIZED.store(true, Ordering::Relaxed);
    } else {
        STOP_SIGNAL.store(signal, Ordering::Relaxed);
    }
}

pub fn install_signals() -> io::Result<()> {
    for signal in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP, libc::SIGWINCH] {
        let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
        action.sa_sigaction = stop_signal as *const () as usize;
        unsafe {
            libc::sigemptyset(&mut action.sa_mask);
            if libc::sigaction(signal, &action, std::ptr::null_mut()) != 0 {
                return Err(io::Error::last_os_error());
            }
        }
    }
    Ok(())
}

pub fn interrupted() -> io::Result<()> {
    match STOP_SIGNAL.load(Ordering::Relaxed) {
        0 => Ok(()),
        signal => Err(io::Error::new(
            io::ErrorKind::Interrupted,
            format!("supervisor received signal {signal}"),
        )),
    }
}

pub fn take_signal() -> Option<i32> {
    match STOP_SIGNAL.swap(0, Ordering::Relaxed) {
        0 => None,
        signal => Some(signal),
    }
}

pub fn take_resize() -> bool {
    RESIZED.swap(false, Ordering::Relaxed)
}

/// Backends and bridged OCI terminal VMs get private process groups. Raw
/// bring-up VMs may retain the foreground group for direct stdio. Both get a
/// parent-death signal and a post-prctl check.
fn own(command: &mut Command, process_group: bool, parent_death_signal: i32) {
    let parent = std::process::id() as libc::pid_t;
    unsafe {
        command.pre_exec(move || {
            if (process_group && libc::setpgid(0, 0) != 0)
                || libc::prctl(libc::PR_SET_PDEATHSIG, parent_death_signal, 0, 0, 0) != 0
            {
                return Err(io::Error::last_os_error());
            }
            if libc::getppid() != parent {
                return Err(io::Error::from_raw_os_error(libc::ECHILD));
            }
            Ok(())
        });
    }
}

pub struct OwnedChild {
    child: Child,
    status: Option<ExitStatus>,
    process_group: bool,
}

impl OwnedChild {
    pub fn spawn(command: &mut Command, process_group: bool) -> io::Result<Self> {
        Self::spawn_with_parent_signal(command, process_group, libc::SIGTERM)
    }

    /// A detached OCI supervisor can be killed directly by the container shim.
    /// Tie the entire backend process to its lifetime, even if SIGTERM is masked.
    pub fn spawn_container(command: &mut Command) -> io::Result<Self> {
        Self::spawn_with_parent_signal(command, true, libc::SIGKILL)
    }

    fn spawn_with_parent_signal(
        command: &mut Command,
        process_group: bool,
        signal: i32,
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

    pub fn stop(&mut self) {
        if self.status.is_some() {
            return;
        }
        // The child has not been reaped, so its PGID cannot have been reused.
        let target = if self.process_group {
            -(self.child.id() as i32)
        } else {
            self.child.id() as i32
        };
        unsafe {
            libc::kill(target, libc::SIGTERM);
        }
        let deadline = Instant::now() + Duration::from_secs(2);
        loop {
            match self.try_wait() {
                Ok(Some(_)) => return,
                Err(_) => break,
                Ok(None) if Instant::now() >= deadline => break,
                Ok(None) => thread::sleep(Duration::from_millis(10)),
            }
        }
        unsafe {
            libc::kill(target, libc::SIGKILL);
        }
        self.status = self.child.wait().ok();
    }
}

impl Drop for OwnedChild {
    fn drop(&mut self) {
        self.stop();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn stops_and_reaps_owned_child() {
        let mut command = Command::new("sleep");
        command.arg("30");
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        child.stop();
        assert!(child.try_wait().unwrap().is_some());
        child.stop(); // cached status, never signals a potentially reused PID
    }

    #[test]
    fn preserves_exit_status() {
        let mut command = Command::new("sh");
        command.args(["-c", "exit 7"]);
        let mut child = OwnedChild::spawn(&mut command, true).unwrap();
        let deadline = Instant::now() + Duration::from_secs(2);
        loop {
            if let Some(status) = child.try_wait().unwrap() {
                assert_eq!(status.code(), Some(7));
                break;
            }
            assert!(Instant::now() < deadline);
            thread::sleep(Duration::from_millis(1));
        }
    }
}
