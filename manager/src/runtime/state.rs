//! Persistent container state: process identity, phase and directory lock.
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::Duration;

use platform::process::ProcessIdentity;
use platform::watch::Watcher;
use rustix::fs::{FlockOperation, flock};
use serde::{Deserialize, Serialize};
use tokio::select;
use tokio::time::{Instant, timeout_at};

#[derive(Serialize, Deserialize)]
pub(super) struct Process {
    pub(super) bundle: PathBuf,
    #[serde(flatten)]
    pub(super) owner: ProcessIdentity,
}

pub(super) fn error(s: &str) -> io::Error {
    io::Error::other(s)
}

pub(super) fn status(control: &Path, p: &Process) -> io::Result<&'static str> {
    if !p.owner.alive()? {
        Ok("stopped")
    } else if control.join("started").try_exists()? {
        Ok("running")
    } else if control.join("created").try_exists()? {
        Ok("created")
    } else {
        Ok("creating")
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
            if !watched_control && control.is_dir() {
                watch.add(control)?;
                watched_control = true;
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

pub(super) fn lock(path: &Path) -> io::Result<File> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(path)?;
    flock(&file, FlockOperation::LockExclusive)?;
    let a = file.metadata()?;
    let b = fs::symlink_metadata(path)?;
    if (a.dev(), a.ino()) != (b.dev(), b.ino()) {
        return Err(error("container directory was replaced"));
    }
    Ok(file)
}
