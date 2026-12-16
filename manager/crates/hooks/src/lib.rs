//! OCI hook descriptions and state delivery in the caller's namespace.
use serde::{Deserialize, Serialize};
use std::fs::File;
use std::io::{self, Seek};
use std::os::fd::FromRawFd;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::Command;
use std::time::{Duration, Instant};

/// One hook invocation. The path is independent of argv[0].
#[derive(Deserialize, Serialize)]
#[serde(deny_unknown_fields)]
pub struct Hook {
    pub path: String,
    #[serde(default)]
    pub args: Vec<String>,
    #[serde(default)]
    pub env: Vec<String>,
    pub timeout: Option<u32>,
}

/// Immutable identity shared by the state command and both hook contexts.
#[derive(Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Identity {
    pub oci_version: String,
    pub id: String,
    pub bundle: std::path::PathBuf,
    #[serde(default, skip_serializing_if = "std::collections::BTreeMap::is_empty")]
    pub annotations: std::collections::BTreeMap<String, String>,
}

/// Observable OCI phases. The runtime owns transitions between them.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum Phase {
    Creating,
    Created,
    Running,
    Stopped,
}

/// OCI state for one observer, without internal process and hook metadata.
#[derive(Serialize)]
pub struct State<'a> {
    #[serde(flatten)]
    identity: &'a Identity,
    pub status: Phase,
    #[serde(skip_serializing_if = "Option::is_none")]
    pid: Option<i32>,
}

impl Identity {
    /// Supply the workload PID as seen in the consumer's namespace.
    pub fn state(&self, status: Phase, pid: i32) -> State<'_> {
        State {
            identity: self,
            status,
            pid: (status != Phase::Stopped).then_some(pid),
        }
    }
}

/// Only these hooks and the immutable identity enter the guest.
#[derive(Serialize, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct ContainerHooks {
    pub create_container: Vec<Hook>,
    pub start_container: Vec<Hook>,
    pub identity: Identity,
}

impl Hook {
    /// Validate the external document before starting the container.
    pub fn validate(&self) -> io::Result<()> {
        if !Path::new(&self.path).is_absolute()
            || self.path.contains('\0')
            || self.timeout == Some(0)
            || self.args.iter().any(|a| a.contains('\0'))
            || self
                .env
                .iter()
                .any(|s| s.contains('\0') || !s.split_once('=').is_some_and(|(k, _)| !k.is_empty()))
        {
            return Err(io::Error::other(
                "invalid OCI hook path, timeout, arguments or environment",
            ));
        }
        Ok(())
    }

    /// Feed the state via stdin without blocking on hooks that never read it.
    pub fn run(&self, state: &State<'_>) -> io::Result<()> {
        // SAFETY: memfd_create returns a fresh descriptor on success.
        let raw = unsafe { libc::memfd_create(c"oci-state".as_ptr(), libc::MFD_CLOEXEC) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        let mut input = unsafe { File::from_raw_fd(raw) };
        serde_json::to_writer(&input, state)?;
        input.rewind()?;
        let mut cmd = Command::new(&self.path);
        cmd.stdin(input)
            // Keep stdout off the runtime protocol even in a minimal
            // container root that has no /dev/null.
            .stdout(io::stderr())
            .env_clear()
            .process_group(0);
        if let Some((arg0, args)) = self.args.split_first() {
            cmd.arg0(arg0).args(args);
        }
        for entry in &self.env {
            let (key, val) = entry
                .split_once('=')
                .ok_or_else(|| io::Error::other("invalid hook environment"))?;
            cmd.env(key, val);
        }
        // A killed lifecycle command cannot enforce its hook deadline.
        // Tie the direct child to that command, including the fork/prctl race.
        let parent = std::process::id() as i32;
        // SAFETY: the pre-exec hook uses only raw process syscalls.
        unsafe {
            cmd.pre_exec(move || {
                if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL, 0, 0, 0) < 0 {
                    return Err(io::Error::last_os_error());
                }
                if libc::getppid() != parent {
                    return Err(io::Error::from_raw_os_error(libc::ECHILD));
                }
                Ok(())
            });
        }
        let mut child = cmd
            .spawn()
            .map_err(|e| io::Error::other(format!("spawn hook {}: {e}", self.path)))?;
        let status = if let Some(secs) = self.timeout {
            let deadline = Instant::now() + Duration::from_secs(secs.into());
            loop {
                if let Some(status) = child.try_wait()? {
                    break status;
                }
                if Instant::now() >= deadline {
                    // The child is unreaped and leads a dedicated process group.
                    unsafe { libc::kill(-(child.id() as i32), libc::SIGKILL) };
                    child.wait()?;
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        format!("hook {} timed out", self.path),
                    ));
                }
                std::thread::sleep(Duration::from_millis(10));
            }
        } else {
            child.wait()?
        };
        if !status.success() {
            return Err(io::Error::other(format!("hook {}: {status}", self.path)));
        }
        Ok(())
    }
}
