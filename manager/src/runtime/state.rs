//! Persistent container state: process identity, phase and directory lock.
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::time::Duration;

use gflux_hooks::{Phase, State};
use platform::process::ProcessIdentity;
use platform::watch::Watcher;
use rustix::fs::{FlockOperation, flock};
use serde::{Deserialize, Serialize};
use tokio::select;
use tokio::time::{Instant, timeout_at};

#[derive(Serialize, Deserialize)]
pub(super) struct Process {
    pub(super) boot_id: String,
    pub(super) identity: gflux_hooks::Identity,
    pub(super) post_hooks: crate::oci::hooks::PostHooks,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub(super) task: Option<super::ownership::Task>,
    #[serde(flatten)]
    pub(super) owner: ProcessIdentity,
}

pub(super) fn boot_id() -> io::Result<String> {
    // A missing procfs must never be mistaken for an absent process record.
    Ok(fs::read_to_string("/proc/sys/kernel/random/boot_id")
        .map_err(|e| io::Error::other(format!("read kernel boot ID: {e}")))?
        .trim()
        .to_owned())
}

impl Process {
    pub(super) fn load(dir: &Path) -> io::Result<Self> {
        let p = Self::record(dir)?;
        if p.boot_id != boot_id()? {
            return Err(error(
                "container belongs to a previous boot, run recover first",
            ));
        }
        Ok(p)
    }

    /// Only restart recovery may consume a record without a matching boot.
    pub(super) fn record(dir: &Path) -> io::Result<Self> {
        let p: Self = serde_json::from_reader(File::open(dir.join("process.json"))?)?;
        let uuid = p.boot_id.len() == 36
            && p.boot_id.bytes().enumerate().all(|(i, c)| match i {
                8 | 13 | 18 | 23 => c == b'-',
                _ => c.is_ascii_hexdigit(),
            });
        if dir.file_name() != Some(p.identity.id.as_ref()) || !uuid {
            return Err(error("invalid container identity or boot ID"));
        }
        Ok(p)
    }

    pub(super) fn state(&self, phase: Phase) -> State<'_> {
        self.identity.state(phase, self.owner.pid)
    }
}

pub(super) fn error(s: &str) -> io::Error {
    io::Error::other(s)
}

pub(super) fn status(control: &Path, p: &Process) -> io::Result<Phase> {
    if !p.owner.alive()? {
        Ok(Phase::Stopped)
    } else if control.join("started").try_exists()? {
        Ok(Phase::Running)
    } else if control.join("created").try_exists()? {
        Ok(Phase::Created)
    } else {
        Ok(Phase::Creating)
    }
}

pub(super) async fn await_marker(control: &Path, name: &str, p: &Process) -> io::Result<()> {
    let parent = control
        .parent()
        .ok_or_else(|| error("missing container state directory"))?;
    let mut watch = Watcher::new(&[parent])?;
    let deadline = Instant::now() + Duration::from_secs(35);
    let wait = async {
        let mut watched_control = false;
        loop {
            // Subscribe before sampling the marker. A guest can publish it
            // immediately after creating the directory and never write again.
            if !watched_control && control.is_dir() {
                watch.add(control)?;
                watched_control = true;
            }
            if control.join(name).try_exists()? {
                return Ok(());
            }
            if let Ok(reason) = fs::read_to_string(control.join("failed")) {
                return Err(io::Error::other(reason));
            }
            if let Ok(reason) = fs::read_to_string(parent.join("supervisor-error")) {
                return Err(io::Error::other(reason));
            }
            if !p.owner.alive()? {
                return Err(error("container exited during lifecycle transition"));
            }
            select! {
                changed = watch.changed() => changed?,
                _ = p.owner.wait_exit() => {}
            }
        }
    };
    match timeout_at(deadline, wait).await {
        Ok(result) => result,
        Err(_) => Err(error("container lifecycle transition timed out")),
    }
}

pub(super) fn open_directory(path: &Path) -> io::Result<File> {
    OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(path)
}

pub(super) fn matches_directory(file: &File, path: &Path) -> io::Result<bool> {
    let a = file.metadata()?;
    match fs::symlink_metadata(path) {
        Ok(b) => Ok((a.dev(), a.ino()) == (b.dev(), b.ino())),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(false),
        Err(e) => Err(e),
    }
}

pub(super) fn lock(path: &Path) -> io::Result<File> {
    let file = open_directory(path)?;
    flock(&file, FlockOperation::LockExclusive)?;
    if !matches_directory(&file, path)? {
        return Err(error("container directory was replaced"));
    }
    Ok(file)
}
