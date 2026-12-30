//! Publish and retire whole OCI generations. The '+' in private names
//! cannot occur in an OCI ID. IDs still get a full path component.
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};

use gflux_hooks::Phase;
use rustix::fs::{CWD, FlockOperation, RenameFlags, flock, renameat_with};

use super::member::Owner;
use super::state::{Process, boot_id, error, lock, matches_directory, open_directory, status};
use super::transition::{Transition, TransitionAction};
use crate::oci::{
    Creation,
    hooks::{Hooks, PostStage},
};
use crate::platform::cgroup::{self, lock_state_root};
use crate::platform::process::ProcessIdentity;

fn retired(dir: &Path) -> PathBuf {
    dir.parent()
        .unwrap()
        .join(".deleting+")
        .join(dir.file_name().unwrap())
}

/// Only one publisher can own the staging directory. No supervisor may
/// consume its contents until publication, so a leftover is disposable.
fn discard_stage(root: &Path) -> io::Result<PathBuf> {
    let stage = root.join(".creating+");
    match fs::remove_dir_all(&stage) {
        Ok(()) => (),
        Err(e) if e.kind() == io::ErrorKind::NotFound => (),
        Err(e) => return Err(e),
    }
    Ok(stage)
}

/// Return the locked generation. Never wait for a live container lock
/// under the root lock: its supervisor may need the root for placement.
pub(super) fn publish(
    dir: &Path,
    plan: Creation,
    member: Option<&Owner>,
    cmd: &mut Command,
) -> io::Result<(Transition, Child, Process, Hooks)> {
    let root = lock_state_root(dir)?;
    let stage = discard_stage(dir.parent().unwrap())?;
    if dir.try_exists()? || retired(dir).try_exists()? {
        return Err(error("container already exists or deletion is incomplete"));
    }
    fs::DirBuilder::new().mode(0o700).create(&stage)?;
    let result = (|| {
        let guard = Transition::arm(dir, lock(&stage)?, TransitionAction::Create, None)?;
        plan.stage(&stage)?;
        if let Some(owner) = member {
            owner.save(&stage)?;
        }
        let mut child = cmd.spawn()?;
        let mut hooks = plan.hooks.unwrap_or_default();
        let record = (|| -> io::Result<Process> {
            let p = Process {
                boot_id: boot_id()?,
                task: super::ownership::Task::capture(&plan.identity),
                identity: plan.identity,
                post_hooks: hooks.take_post(),
                owner: ProcessIdentity::capture(child.id() as i32)?,
            };
            // The supervisor is still behind the root lock. Make its
            // recovery record durable before it can acquire resources.
            let record = File::create_new(stage.join("process.json"))?;
            serde_json::to_writer(&record, &p)?;
            record.sync_all()?;
            open_directory(&stage)?.sync_all()?;
            renameat_with(CWD, &stage, CWD, dir, RenameFlags::NOREPLACE)?;
            if let Err(e) = root.sync_all() {
                // Still behind the publication barrier. Withdraw the ID
                // before reporting failure to the creator.
                fs::rename(dir, &stage)?;
                return Err(e);
            }
            Ok(p)
        })();
        match record {
            Ok(p) => Ok((guard, child, p, hooks)),
            Err(e) => {
                let _ = child.kill();
                let _ = child.wait();
                Err(e)
            }
        }
    })();
    if result.is_err() && stage.try_exists()? {
        fs::remove_dir_all(stage)?;
    }
    result
}

/// The publisher holds the root lock across spawn and rename. If create
/// died before rename, exit without touching any later use of this ID.
pub(super) fn await_publication(dir: &Path) -> io::Result<()> {
    let _root = lock_state_root(dir)?;
    let p = Process::load(dir)?;
    if p.owner.pid != std::process::id() as i32 || !p.owner.alive()? {
        return Err(error("supervisor does not own this container generation"));
    }
    Ok(())
}

/// The directory lock follows the inode across rename. Keep the ID
/// reserved until every poststop attempt has been acknowledged.
pub(super) fn retire(dir: &Path, p: &Process, recovering: bool) -> io::Result<()> {
    let pending = retired(dir);
    fs::DirBuilder::new()
        .mode(0o700)
        .recursive(true)
        .create(pending.parent().unwrap())?;
    renameat_with(CWD, dir, CWD, &pending, RenameFlags::NOREPLACE)?;
    finish(&pending, p, recovering)
}

fn finish(pending: &Path, p: &Process, recovering: bool) -> io::Result<()> {
    // Also cover a retry after an interrupted rename, before callbacks.
    let retired = pending.parent().unwrap();
    open_directory(retired)?.sync_all()?;
    open_directory(retired.parent().unwrap())?.sync_all()?;
    p.notify_post(PostStage::Stopped, pending, recovering)?;
    // Persist removal of the record before dropping acknowledgements.
    fs::remove_file(pending.join("process.json"))?;
    prune(pending)
}

fn prune(pending: &Path) -> io::Result<()> {
    open_directory(pending)?.sync_all()?;
    fs::remove_dir_all(pending)?;
    open_directory(pending.parent().unwrap())?.sync_all()
}

/// Pin one generation before waiting for a concurrent operation. Its
/// directory may have moved, disappeared or been replaced during the wait.
pub(super) fn lock_delete(dir: &Path) -> io::Result<Option<File>> {
    let pending = retired(dir);
    let guard = {
        let _root = lock_state_root(dir)?;
        discard_stage(dir.parent().unwrap())?;
        match open_directory(dir) {
            Ok(file) => file,
            Err(e) if e.kind() == io::ErrorKind::NotFound => match open_directory(&pending) {
                Ok(file) => file,
                Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(None),
                Err(e) => return Err(e),
            },
            Err(e) => return Err(e),
        }
    };
    flock(&guard, FlockOperation::LockExclusive)?;
    if matches_directory(&guard, dir)? {
        return Ok(Some(guard));
    }
    if matches_directory(&guard, &pending)? {
        let _transition = Transition::arm(dir, guard, TransitionAction::Delete, None)?;
        resume_retired(&pending, false)?;
    }
    Ok(None)
}

/// The peer already shares the original lock. Never reopen an ID and act
/// on a later generation just because its predecessor disappeared.
pub(super) fn published(dir: &Path, guard: &File, creating: bool) -> io::Result<bool> {
    if creating {
        let _root = lock_state_root(dir)?;
        let stage = dir.parent().unwrap().join(".creating+");
        if matches_directory(guard, &stage)? {
            fs::remove_dir_all(stage)?;
            return Ok(false);
        }
    }
    if matches_directory(guard, dir)? {
        return Ok(true);
    }
    let pending = retired(dir);
    if matches_directory(guard, &pending)? {
        resume_retired(&pending, false)?;
    }
    Ok(false)
}

fn resume_retired(pending: &Path, recovering: bool) -> io::Result<()> {
    let record = if recovering {
        Process::record(pending)
    } else {
        Process::load(pending)
    };
    match record {
        Ok(p) => finish(pending, &p, recovering),
        Err(e) if e.kind() == io::ErrorKind::NotFound => prune(pending),
        Err(e) => Err(e),
    }
}

fn discard_previous_cgroups(root: &Path, boot: &str) -> io::Result<()> {
    let guard = lock(root)?;
    cgroup::discard_previous(root, boot)?;
    guard.sync_all()
}

/// Restart recovery never uses a previous boot's PIDs, namespace paths,
/// cgroup inodes or shim identity. A named recovery can also finish
/// poststart for a live generation when both the CLI and its peer died.
pub(super) fn recover(root: &Path, id: Option<&str>) -> io::Result<()> {
    let boot = boot_id()?;
    if let Some(id) = id {
        let dir = root.join(id);
        let _guard = match lock(&dir) {
            Ok(file) => file,
            Err(e) if e.kind() == io::ErrorKind::NotFound => {
                let pending = retired(&dir);
                let _guard = lock(&pending)?;
                return match Process::record(&pending) {
                    Ok(p) => {
                        if p.boot_id != boot {
                            discard_previous_cgroups(root, &boot)?;
                        }
                        finish(&pending, &p, true)
                    }
                    Err(e) if e.kind() == io::ErrorKind::NotFound => prune(&pending),
                    Err(e) => Err(e),
                };
            }
            Err(e) => return Err(e),
        };
        let p = Process::record(&dir)?;
        if p.boot_id != boot {
            discard_previous_cgroups(root, &boot)?;
            return retire(&dir, &p, true);
        }
        if status(&dir.join("control"), &p)? != Phase::Running {
            return Err(error("poststart recovery requires a running container"));
        }
        return p.notify_post(PostStage::Started, &dir, true);
    }
    {
        let guard = lock(root)?;
        discard_stage(root)?;
        cgroup::discard_previous(root, &boot)?;
        guard.sync_all()?;
    }
    // Collect retired entries first. Never revisit an instance which
    // failed midway through retirement during this invocation.
    let pending = root.join(".deleting+");
    let mut failures = 0;
    for parent in [&pending, root] {
        if !parent.try_exists()? {
            continue;
        }
        // Snapshot names before renaming entries out of this directory.
        let entries = fs::read_dir(parent)?.collect::<io::Result<Vec<_>>>()?;
        for entry in entries {
            if !entry
                .file_name()
                .to_str()
                .is_some_and(crate::oci::pod::valid_id)
                || !entry.file_type()?.is_dir()
            {
                continue;
            }
            let dir = entry.path();
            if let Err(e) = recover_previous(&dir, parent == pending, &boot) {
                eprintln!("gflux-runtime: recover {}: {e}", dir.display());
                failures += 1;
            }
        }
    }
    if failures > 0 {
        return Err(io::Error::other(format!(
            "{failures} container recovery failures"
        )));
    }
    Ok(())
}

fn recover_previous(dir: &Path, pending: bool, boot: &str) -> io::Result<()> {
    let guard = match open_directory(dir) {
        Ok(file) => file,
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(()),
        Err(e) => return Err(e),
    };
    flock(&guard, FlockOperation::LockExclusive)?;
    if !matches_directory(&guard, dir)? {
        return Ok(());
    }
    let p = match Process::record(dir) {
        Ok(p) => p,
        Err(e) if e.kind() == io::ErrorKind::NotFound && pending => return prune(dir),
        Err(e) if e.kind() == io::ErrorKind::NotFound => return Ok(()),
        Err(e) => return Err(e),
    };
    if p.boot_id == boot {
        return Ok(());
    }
    if pending {
        finish(dir, &p, true)
    } else {
        retire(dir, &p, true)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::oci::hooks::PostHooks;
    use gflux_hooks::Identity;
    use std::collections::BTreeMap;
    use std::sync::atomic::{AtomicUsize, Ordering};

    static NEXT: AtomicUsize = AtomicUsize::new(0);
    const OLD_BOOT: &str = "00000000-0000-4000-8000-000000000001";

    struct TempRoot(PathBuf);
    impl TempRoot {
        fn new() -> Self {
            let dir = std::env::temp_dir().join(format!(
                "gflux-recovery-test-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::DirBuilder::new().mode(0o700).create(&dir).unwrap();
            Self(dir)
        }
    }
    impl Drop for TempRoot {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn write_process(dir: &Path, id: &str, boot: &str) {
        fs::create_dir_all(dir).unwrap();
        let owner = ProcessIdentity::capture(std::process::id() as i32).unwrap();
        let record = Process {
            boot_id: boot.into(),
            identity: Identity {
                oci_version: "1.2.0".into(),
                id: id.into(),
                bundle: dir.to_owned(),
                annotations: BTreeMap::new(),
            },
            post_hooks: PostHooks::default(),
            task: None,
            owner,
        };
        serde_json::to_writer(File::create_new(dir.join("process.json")).unwrap(), &record)
            .unwrap();
    }

    #[test]
    fn recovers_creating_and_deleting_leftovers_and_filters_by_boot_id() {
        let root = TempRoot::new();
        let current_boot = boot_id().unwrap();
        assert_ne!(current_boot, OLD_BOOT);

        // Crash leftover from an interrupted create.
        let stage = root.0.join(".creating+");
        fs::create_dir(&stage).unwrap();
        fs::write(stage.join("partial"), b"stale").unwrap();

        // Crash leftovers in .deleting+: one with a previous-boot record, one already pruned of process.json.
        let deleting_old = root.0.join(".deleting+/old-deleting");
        write_process(&deleting_old, "old-deleting", OLD_BOOT);
        let deleting_bare = root.0.join(".deleting+/bare-deleting");
        fs::create_dir_all(&deleting_bare).unwrap();

        // One previous-boot live directory and one current-boot live directory.
        let old_live = root.0.join("old-live");
        write_process(&old_live, "old-live", OLD_BOOT);
        let current_live = root.0.join("current-live");
        write_process(&current_live, "current-live", &current_boot);

        recover(&root.0, None).unwrap();

        assert!(!stage.exists());
        assert!(!deleting_old.exists());
        assert!(!deleting_bare.exists());
        assert!(!old_live.exists());
        assert!(current_live.exists());

        // Named recovery rejects a current-boot container that is not running.
        assert!(recover(&root.0, Some("current-live")).is_err());
        assert!(current_live.exists());

        // Named recovery retires a previous-boot container.
        let named_old = root.0.join("named-old");
        write_process(&named_old, "named-old", OLD_BOOT);
        recover(&root.0, Some("named-old")).unwrap();
        assert!(!named_old.exists());
    }
}
