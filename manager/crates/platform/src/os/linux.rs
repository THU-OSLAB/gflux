use super::{Accelerator, Capabilities, Os, Platform};
use crate::process::ManagedProcess;
use std::io;
use std::mem::size_of;
use std::os::unix::process::CommandExt;
use std::process::{Child, Command, ExitStatus};
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::thread;
use std::time::{Duration, Instant};

pub(super) struct Linux;
pub(super) static PLATFORM: Linux = Linux;
impl Platform for Linux {
    fn os(&self) -> Os {
        Os::Linux
    }
    fn capabilities(&self) -> Capabilities {
        Capabilities {
            accelerators: &[Accelerator::Kvm, Accelerator::Tcg],
            default_accelerator: Accelerator::Kvm,
            exact_cpu_affinity: true,
            oci: true,
            virtiofs: true,
            bridged_terminal: true,
        }
    }
    fn storage_provider(&self) -> Option<&dyn crate::exports::StorageProvider> {
        Some(&crate::exports::VirtioFs)
    }
    fn console_provider(&self) -> Option<&dyn crate::console::ConsoleProvider> {
        Some(&crate::console::LinuxConsole)
    }
    fn check_vm_support(&self, _: Accelerator) -> io::Result<()> {
        Ok(())
    }
    fn qemu_binary(&self) -> &'static str {
        "qemu-system-x86_64"
    }
    fn spawn(
        &self,
        command: &mut Command,
        private_group: bool,
    ) -> io::Result<Box<dyn ManagedProcess>> {
        Ok(Box::new(OwnedChild::spawn(command, private_group)?))
    }
    fn pin_thread(&self, tid: u32, cpu: usize) -> io::Result<()> {
        if cpu >= libc::CPU_SETSIZE as usize || tid > i32::MAX as u32 {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "CPU or thread ID exceeds Linux affinity capacity",
            ));
        }
        let mut set: libc::cpu_set_t = unsafe { std::mem::zeroed() };
        unsafe { libc::CPU_SET(cpu, &mut set) };
        if unsafe { libc::sched_setaffinity(tid as i32, size_of::<libc::cpu_set_t>(), &set) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }
}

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

/// Host processes and bridged OCI terminal VMs get private process groups. Raw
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

    /// The Linux host process runs the guest kernel and the container
    /// workload, and its parent is the OCI supervisor. The shim stops a
    /// container by SIGKILLing that supervisor and then waiting for the init
    /// exit, so the host process must die with its parent; a detached host
    /// process would keep the workload alive and the delete path could never
    /// reap it. The supervisor itself is spawned without a parent-death signal
    /// because it outlives the short-lived `create` command.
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

use serde::{Deserialize, Serialize};
use std::fs;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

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
