//! Persistent container state: process identity, phase and directory lock.
use gflux_manager_platform::process::ProcessIdentity;
use serde::{Deserialize, Serialize};
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::MetadataExt;
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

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

pub(super) fn await_marker(control: &Path, name: &str, p: &Process) -> io::Result<()> {
    let until = Instant::now() + Duration::from_secs(35);
    loop {
        if control.join(name).try_exists()? {
            return Ok(());
        }
        if let Ok(reason) = fs::read_to_string(control.join("failed")) {
            return Err(io::Error::other(reason));
        }
        if !p.owner.alive()? {
            if let Some(dir) = control.parent()
                && let Ok(reason) = fs::read_to_string(dir.join("supervisor-error"))
            {
                return Err(io::Error::other(reason));
            }
            return Err(error("container exited during lifecycle transition"));
        }
        if Instant::now() >= until {
            return Err(error("container lifecycle transition timed out"));
        }
        std::thread::sleep(Duration::from_millis(10));
    }
}

pub(super) fn lock(path: &Path) -> io::Result<File> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(path)?;
    if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX) } != 0 {
        return Err(io::Error::last_os_error());
    }
    let a = file.metadata()?;
    let b = fs::symlink_metadata(path)?;
    if (a.dev(), a.ino()) != (b.dev(), b.ino()) {
        return Err(error("container directory was replaced"));
    }
    Ok(file)
}
