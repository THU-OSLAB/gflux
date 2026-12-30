//! OCI hook descriptions and state delivery in the caller's namespace.
use serde::{Deserialize, Serialize};
use std::fs::File;
use std::io::{self, Seek};
use std::os::fd::FromRawFd;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::Command;
use std::time::{Duration, Instant};

/// One OCI hook invocation. `path` is executed independently of `args[0]`.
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

/// Immutable container identity shared by `state` and both host/guest hook contexts.
#[derive(Clone, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct Identity {
    pub oci_version: String,
    pub id: String,
    pub bundle: std::path::PathBuf,
    #[serde(default, skip_serializing_if = "std::collections::BTreeMap::is_empty")]
    pub annotations: std::collections::BTreeMap<String, String>,
}

/// Observable OCI lifecycle phases. The runtime owns transitions between them.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum Phase {
    Creating,
    Created,
    Running,
    Stopped,
}

/// OCI state document rendered for one observer, without internal runtime metadata.
#[derive(Serialize)]
pub struct State<'a> {
    #[serde(flatten)]
    identity: &'a Identity,
    pub status: Phase,
    #[serde(skip_serializing_if = "Option::is_none")]
    pid: Option<i32>,
}

impl Identity {
    /// Build an OCI state view with `pid` as seen in the consumer's namespace.
    /// `pid` is omitted when `status == Phase::Stopped`.
    pub fn state(&self, status: Phase, pid: i32) -> State<'_> {
        State {
            identity: self,
            status,
            pid: (status != Phase::Stopped).then_some(pid),
        }
    }
}

/// Container-namespace hooks and immutable identity passed into the guest.
#[derive(Serialize, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub struct ContainerHooks {
    pub create_container: Vec<Hook>,
    pub start_container: Vec<Hook>,
    pub identity: Identity,
}

impl Hook {
    /// Validate external OCI hook fields at the admission boundary.
    pub fn validate(&self) -> io::Result<()> {
        if !Path::new(&self.path).is_absolute() || self.path.contains('\0') {
            return Err(io::Error::other(format!(
                "OCI hook path {:?} must be absolute without NUL bytes",
                self.path
            )));
        }
        if self.timeout == Some(0) {
            return Err(io::Error::other(format!(
                "OCI hook {:?} timeout must be positive, got 0",
                self.path
            )));
        }
        if let Some(arg) = self.args.iter().find(|a| a.contains('\0')) {
            return Err(io::Error::other(format!(
                "OCI hook {:?} argument {:?} contains a NUL byte",
                self.path, arg
            )));
        }
        if let Some(entry) = self
            .env
            .iter()
            .find(|s| s.contains('\0') || !s.split_once('=').is_some_and(|(k, _)| !k.is_empty()))
        {
            return Err(io::Error::other(format!(
                "OCI hook {:?} environment entry {:?} must be KEY=VALUE with a non-empty key",
                self.path, entry
            )));
        }
        Ok(())
    }

    /// Execute the validated hook, feeding serialized `state` via a memfd stdin
    /// so hooks that never read stdin cannot block.
    pub fn run(&self, state: &State<'_>) -> io::Result<()> {
        // SAFETY: memfd_create returns a fresh descriptor on success.
        let raw = unsafe { libc::memfd_create(c"oci-state".as_ptr(), libc::MFD_CLOEXEC) };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: `raw` is a newly created, uniquely owned descriptor.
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
                .expect("hook env validated at OCI admission");
            debug_assert!(!key.is_empty());
            cmd.env(key, val);
        }
        // A killed lifecycle command cannot enforce its hook deadline.
        // Tie the direct child to that command, including the fork/prctl race.
        let parent = std::process::id() as i32;
        // SAFETY: the pre-exec hook uses only async-signal-safe raw syscalls.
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
