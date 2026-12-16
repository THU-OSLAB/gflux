//! Publish and retire whole OCI generations. The '+' in private names
//! cannot occur in an OCI ID. IDs still get a full path component.
use std::fs::{self, File};
use std::io;
use std::os::unix::fs::DirBuilderExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};

use gflux_hooks::Phase;
use platform::cgroup::lock_state_root;
use platform::process::ProcessIdentity;
use rustix::fs::{CWD, FlockOperation, RenameFlags, flock, renameat_with};

use super::member::Owner;
use super::state::{Process, error, lock, matches_directory, open_directory};
use super::transition::{self, Transition};
use crate::oci::{Creation, hooks::Hooks};

fn retired(dir: &Path) -> PathBuf {
    dir.parent()
        .unwrap()
        .join(".deleting+")
        .join(dir.file_name().unwrap())
}

/// Only one publisher can own the staging directory. No supervisor may
/// consume its contents until publication, so a leftover is disposable.
fn discard_stage(dir: &Path) -> io::Result<PathBuf> {
    let stage = dir.parent().unwrap().join(".creating+");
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
    let _root = lock_state_root(dir)?;
    let stage = discard_stage(dir)?;
    if dir.try_exists()? || retired(dir).try_exists()? {
        return Err(error("container already exists or deletion is incomplete"));
    }
    fs::DirBuilder::new().mode(0o700).create(&stage)?;
    let result = (|| {
        let guard = Transition::arm(dir, lock(&stage)?, transition::CREATE, None)?;
        plan.stage(&stage)?;
        if let Some(owner) = member {
            owner.save(&stage)?;
        }
        let mut child = cmd.spawn()?;
        let mut hooks = plan.hooks.unwrap_or_default();
        let record = (|| -> io::Result<Process> {
            let p = Process {
                task: super::ownership::Task::capture(&plan.identity),
                identity: plan.identity,
                post_hooks: hooks.take_post(),
                owner: ProcessIdentity::capture(child.id() as i32)?,
            };
            serde_json::to_writer(File::create_new(stage.join("process.json"))?, &p)?;
            renameat_with(CWD, &stage, CWD, dir, RenameFlags::NOREPLACE)?;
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
    if result.is_err() {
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
pub(super) fn retire(dir: &Path, p: &Process) -> io::Result<()> {
    let pending = retired(dir);
    fs::DirBuilder::new()
        .mode(0o700)
        .recursive(true)
        .create(pending.parent().unwrap())?;
    renameat_with(CWD, dir, CWD, &pending, RenameFlags::NOREPLACE)?;
    finish(&pending, p)
}

fn finish(pending: &Path, p: &Process) -> io::Result<()> {
    p.post_hooks.poststop(&p.state(Phase::Stopped), pending)?;
    // Remove the record first. A crash during recursive removal must
    // never replay hooks whose acknowledgements have already disappeared.
    fs::remove_file(pending.join("process.json"))?;
    fs::remove_dir_all(pending)
}

/// Pin one generation before waiting for a concurrent operation. Its
/// directory may have moved, disappeared or been replaced during the wait.
pub(super) fn lock_delete(dir: &Path) -> io::Result<Option<File>> {
    let pending = retired(dir);
    let guard = {
        let _root = lock_state_root(dir)?;
        discard_stage(dir)?;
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
        let _transition = Transition::arm(dir, guard, transition::DELETE, None)?;
        resume_retired(&pending)?;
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
        resume_retired(&pending)?;
    }
    Ok(false)
}

fn resume_retired(pending: &Path) -> io::Result<()> {
    match Process::load(pending) {
        Ok(p) => finish(pending, &p),
        Err(e) if e.kind() == io::ErrorKind::NotFound => fs::remove_dir_all(pending),
        Err(e) => Err(e),
    }
}
