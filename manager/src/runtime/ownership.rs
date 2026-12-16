//! Identify the containerd task that requested a detached OCI generation.
//! Losing a daemon connection or an ancestor alone never authorizes cleanup.
use std::env;
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::MetadataExt;
use std::path::Path;

use gflux_hooks::{Identity, Phase};
use platform::process::ProcessIdentity;
use rustix::fs::{AtFlags, statat};
use rustix::io::Errno;
use serde::{Deserialize, Serialize};

use super::member;
use super::state::{Process, error, open_directory};

#[derive(Deserialize, Serialize)]
pub(super) struct Task {
    shim: ProcessIdentity,
    namespace: String,
    pid_namespace: u64,
    parent: (u64, u64),
    bundle: (u64, u64),
}

impl Task {
    /// Only a direct runc-v2 shim invocation with matching task layout can
    /// opt a generation into reconciliation. Unknown launchers stay detached.
    pub(super) fn capture(identity: &Identity) -> Option<Self> {
        let namespace = env::var("NAMESPACE").ok()?;
        let address = env::var("GRPC_ADDRESS").ok()?;
        let bundle = &identity.bundle;
        let parent = bundle.parent()?;
        if bundle.file_name()? != identity.id.as_str()
            || parent.file_name()? != namespace.as_str()
            || parent.parent()?.file_name()? != "io.containerd.runtime.v2.task"
        {
            return None;
        }
        let pid = rustix::process::getppid()?.as_raw_pid();
        let shim = ProcessIdentity::capture(pid).ok()?;
        let proc = Path::new("/proc").join(pid.to_string());
        if fs::read_link(proc.join("exe")).ok()?.file_name()? != "containerd-shim-runc-v2" {
            return None;
        }
        let args = fs::read(proc.join("cmdline")).ok()?;
        let args: Vec<_> = args.split(|&b| b == 0).collect();
        let matches = |key: &str, value: &str| {
            args.windows(2)
                .any(|pair| pair == [key.as_bytes(), value.as_bytes()])
        };
        let group = identity
            .annotations
            .get("io.kubernetes.cri.sandbox-id")
            .unwrap_or(&identity.id);
        if !matches("-namespace", &namespace)
            || !matches("-address", &address)
            || !matches("-id", group)
            || !shim.alive().ok()?
        {
            return None;
        }
        let parent = open_directory(parent).ok()?.metadata().ok()?;
        let bundle = open_directory(bundle).ok()?.metadata().ok()?;
        Some(Self {
            shim,
            namespace,
            pid_namespace: fs::metadata("/proc/self/ns/pid").ok()?.ino(),
            parent: (parent.dev(), parent.ino()),
            bundle: (bundle.dev(), bundle.ino()),
        })
    }

    fn ownership(&self, dir: &Path, process: &Process) -> io::Result<Ownership> {
        // Numeric PIDs and their start times must be interpreted from
        // the same PID namespace in which the task was created.
        if fs::metadata("/proc/self/ns/pid")?.ino() != self.pid_namespace {
            return Err(error("task belongs to a different PID namespace"));
        }
        if self.shim.alive()? {
            return Ok(Ownership::Managed);
        }
        // Resolve the final component relative to the original namespace
        // directory. A missing mount or replaced parent is ambiguous.
        let identity = &process.identity;
        let parent = open_directory(
            identity
                .bundle
                .parent()
                .ok_or_else(|| error("missing task parent"))?,
        )?;
        let meta = parent.metadata()?;
        if (meta.dev(), meta.ino()) != self.parent {
            return Ok(Ownership::Replaced);
        }
        match statat(&parent, identity.id.as_str(), AtFlags::SYMLINK_NOFOLLOW) {
            Ok(entry) if (entry.st_dev, entry.st_ino) == self.bundle => {
                return Ok(Ownership::Pending);
            }
            Ok(_) => return Ok(Ownership::Replaced),
            Err(Errno::NOENT) => (),
            Err(e) => return Err(e.into()),
        }
        if member::has_members(dir, process)? {
            return Ok(Ownership::HasMembers);
        }
        Ok(Ownership::Orphaned)
    }
}

#[derive(Serialize, PartialEq)]
#[serde(rename_all = "camelCase")]
enum Ownership {
    Untracked,
    Managed,
    Pending,
    Replaced,
    HasMembers,
    Orphaned,
}

#[derive(Serialize)]
#[serde(rename_all = "camelCase")]
pub(super) struct Report<'a> {
    id: &'a str,
    generation: String,
    ownership: Ownership,
    #[serde(skip_serializing_if = "Option::is_none")]
    namespace: Option<&'a str>,
    #[serde(skip_serializing_if = "Option::is_none")]
    shim_pid: Option<i32>,
    status: Phase,
}

impl<'a> Report<'a> {
    /// Evaluate under the target lock, including on a removal request.
    pub(super) fn inspect(
        dir: &Path,
        guard: &File,
        p: &'a Process,
        status: Phase,
    ) -> io::Result<Self> {
        let meta = guard.metadata()?;
        let generation = format!(
            "{}-{}-{}-{}-{}",
            p.boot_id,
            meta.dev(),
            meta.ino(),
            p.owner.pid,
            p.owner.start_ticks
        );
        let ownership = match &p.task {
            Some(task) => task.ownership(dir, p)?,
            None => Ownership::Untracked,
        };
        Ok(Self {
            id: &p.identity.id,
            generation,
            ownership,
            namespace: p.task.as_ref().map(|task| task.namespace.as_str()),
            shim_pid: p.task.as_ref().map(|task| task.shim.pid),
            status,
        })
    }

    pub(super) fn require_orphan(&self, generation: &str) -> io::Result<()> {
        if self.generation != generation {
            return Err(error("container generation changed"));
        }
        if self.ownership != Ownership::Orphaned {
            return Err(error("container is not an abandoned containerd task"));
        }
        Ok(())
    }
}
