//! Identify the containerd task that requested a detached OCI generation.
//! Losing a daemon connection or an ancestor alone never authorizes cleanup.
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::MetadataExt;
use std::path::Path;

use gflux_hooks::{Identity, Phase};
use rustix::fs::{AtFlags, statat};
use rustix::io::Errno;
use serde::{Deserialize, Serialize};

use super::member;
use super::state::{Process, error, open_directory};
use crate::platform::env::containerd_endpoint_utf8;
use crate::platform::fs::inode_id;
use crate::platform::process::ProcessIdentity;

/// Captured containerd-shim-runc-v2 task provenance for orphan reconciliation.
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
        let (address, namespace) = containerd_endpoint_utf8()?;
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
            .get(crate::oci::pod::SANDBOX_ID)
            .unwrap_or(&identity.id);
        if !matches("-namespace", &namespace)
            || !matches("-address", &address)
            || !matches("-id", group)
            || !shim.alive().ok()?
        {
            return None;
        }
        let parent = inode_id(&open_directory(parent).ok()?.metadata().ok()?);
        let bundle = inode_id(&open_directory(bundle).ok()?.metadata().ok()?);
        Some(Self {
            shim,
            namespace,
            pid_namespace: fs::metadata("/proc/self/ns/pid").ok()?.ino(),
            parent,
            bundle,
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
        if inode_id(&parent.metadata()?) != self.parent {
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

#[derive(Debug, PartialEq, Eq, Serialize)]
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
        let (dev, ino) = inode_id(&guard.metadata()?);
        let generation = format!(
            "{}-{}-{}-{}-{}",
            p.boot_id, dev, ino, p.owner.pid, p.owner.start_ticks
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

#[cfg(test)]
mod tests {
    use super::*;
    use crate::oci::hooks::PostHooks;
    use crate::runtime::state::boot_id;
    use std::collections::BTreeMap;
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicUsize, Ordering};

    static NEXT: AtomicUsize = AtomicUsize::new(0);

    struct TempDir(PathBuf);
    impl TempDir {
        fn new() -> Self {
            let dir = std::env::temp_dir().join(format!(
                "gflux-ownership-test-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::create_dir(&dir).unwrap();
            Self(dir)
        }
    }
    impl Drop for TempDir {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn process(id: &str, bundle: PathBuf, task: Option<Task>, sandbox: bool) -> Process {
        let mut annotations = BTreeMap::new();
        if sandbox {
            annotations.insert(crate::oci::pod::CONTAINER_TYPE.into(), "sandbox".into());
            annotations.insert(crate::oci::pod::SANDBOX_ID.into(), id.into());
        }
        Process {
            boot_id: boot_id().unwrap(),
            identity: Identity {
                oci_version: "1.2.0".into(),
                id: id.into(),
                bundle,
                annotations,
            },
            post_hooks: PostHooks::default(),
            task,
            owner: ProcessIdentity::capture(std::process::id() as i32).unwrap(),
        }
    }

    #[test]
    fn classifies_all_ownership_states_and_gates_orphan_removal() {
        let root = TempDir::new();
        let state_dir = root.0.join("alpha");
        fs::create_dir(&state_dir).unwrap();
        let guard = open_directory(&state_dir).unwrap();

        let task_parent = root.0.join("ns");
        let bundle = task_parent.join("alpha");
        fs::create_dir_all(&bundle).unwrap();

        let live_shim = ProcessIdentity::capture(std::process::id() as i32).unwrap();
        let dead_shim = ProcessIdentity {
            pid: live_shim.pid,
            start_ticks: live_shim.start_ticks.wrapping_add(1),
        };
        let pid_ns = fs::metadata("/proc/self/ns/pid").unwrap().ino();
        let parent_id = inode_id(&fs::metadata(&task_parent).unwrap());
        let bundle_id = inode_id(&fs::metadata(&bundle).unwrap());

        // 1. Untracked (no containerd task recorded).
        let p = process("alpha", bundle.clone(), None, false);
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Running).unwrap();
        assert_eq!(report.ownership, Ownership::Untracked);
        assert!(report.require_orphan(&report.generation).is_err());

        // 2. Managed (original shim process is still alive).
        let p = process(
            "alpha",
            bundle.clone(),
            Some(Task {
                shim: live_shim,
                namespace: "default".into(),
                pid_namespace: pid_ns,
                parent: parent_id,
                bundle: bundle_id,
            }),
            false,
        );
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Running).unwrap();
        assert_eq!(report.ownership, Ownership::Managed);
        assert!(report.require_orphan(&report.generation).is_err());

        // 3. Pending (shim exited, original bundle still present at parent/id).
        let dead_task = || Task {
            shim: dead_shim.clone(),
            namespace: "default".into(),
            pid_namespace: pid_ns,
            parent: parent_id,
            bundle: bundle_id,
        };
        let p = process("alpha", bundle.clone(), Some(dead_task()), false);
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Running).unwrap();
        assert_eq!(report.ownership, Ownership::Pending);
        assert!(report.require_orphan(&report.generation).is_err());

        // 4. Replaced (bundle directory inode replaced at same path; rename keeps old inode live).
        let old_bundle = root.0.join("old-bundle");
        fs::rename(&bundle, &old_bundle).unwrap();
        fs::create_dir(&bundle).unwrap();
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Running).unwrap();
        assert_eq!(report.ownership, Ownership::Replaced);

        // 5. Orphaned (bundle removed, no members).
        fs::remove_dir(&bundle).unwrap();
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Stopped).unwrap();
        assert_eq!(report.ownership, Ownership::Orphaned);
        assert!(report.require_orphan(&report.generation).is_ok());
        assert!(report.require_orphan("wrong-generation").is_err());

        // 6. HasMembers (sandbox with a dependent member referencing it).
        let sandbox = process("alpha", bundle.clone(), Some(dead_task()), true);
        let member_dir = root.0.join("beta");
        fs::create_dir(&member_dir).unwrap();
        fs::write(
            member_dir.join("pod.json"),
            serde_json::to_vec(&serde_json::json!({
                "sandbox": "alpha",
                "process": sandbox.owner,
            }))
            .unwrap(),
        )
        .unwrap();
        let report = Report::inspect(&state_dir, &guard, &sandbox, Phase::Running).unwrap();
        assert_eq!(report.ownership, Ownership::HasMembers);
        assert!(report.require_orphan(&report.generation).is_err());
        fs::remove_dir_all(&member_dir).unwrap();

        // 7. Replaced parent directory inode (rename keeps old inode live).
        let old_parent = root.0.join("old-ns");
        fs::rename(&task_parent, &old_parent).unwrap();
        fs::create_dir(&task_parent).unwrap();
        let report = Report::inspect(&state_dir, &guard, &p, Phase::Stopped).unwrap();
        assert_eq!(report.ownership, Ownership::Replaced);
    }
}
