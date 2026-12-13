//! OCI member lifetime in an existing Linux Pod guest.
use std::collections::BTreeMap;
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsFd, OwnedFd};
use std::path::{Path, PathBuf};

use platform::exports::tree;
use platform::process::ProcessIdentity;
use rustix::io::Errno;
use rustix::mount::{
    MountFlags, MountPropagationFlags as Propagation, UnmountFlags, mount, mount_change, unmount,
};
use rustix::thread::{
    ThreadNameSpaceType as Ns, UnshareFlags, move_into_thread_name_spaces, unshare_unsafe,
};
use serde::{Deserialize, Serialize};

use crate::launch::linux::{agent, pod, release_startup_heap};
use crate::oci;
use crate::runtime::exec;
use crate::runtime::state::{Process, error, status};

#[derive(Serialize, Deserialize)]
pub(super) struct Owner {
    sandbox: String,
    process: ProcessIdentity,
}

impl Owner {
    /// Called with the sandbox directory locked across the whole create.
    pub(super) fn running(sandbox: &Path) -> io::Result<Self> {
        let p: Process = serde_json::from_reader(File::open(sandbox.join("process.json"))?)?;
        let annotations: BTreeMap<String, String> =
            serde_json::from_reader(File::open(sandbox.join("annotations.json"))?)?;
        if annotations
            .get("io.kubernetes.cri.container-type")
            .map(String::as_str)
            != Some("sandbox")
            || status(&sandbox.join("control"), &p)? != "running"
        {
            return Err(error("member requires a running CRI sandbox"));
        }
        Ok(Self {
            sandbox: sandbox.file_name().unwrap().to_str().unwrap().to_owned(),
            process: p.owner,
        })
    }

    pub(super) fn save(&self, state: &Path) -> io::Result<()> {
        Ok(serde_json::to_writer(
            File::create_new(state.join("pod.json"))?,
            self,
        )?)
    }

    pub(super) fn load(state: &Path) -> io::Result<Option<Self>> {
        match File::open(state.join("pod.json")) {
            Ok(file) => Ok(Some(serde_json::from_reader(file)?)),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(None),
            Err(e) => Err(e),
        }
    }

    pub(super) fn sandbox(&self, state: &Path) -> PathBuf {
        state.parent().unwrap().join(&self.sandbox)
    }

    pub(super) fn connect(&self, state: &Path) -> io::Result<OwnedFd> {
        let channel = agent::connect(&self.sandbox(state))?;
        if !self.process.alive()? {
            return Err(error("Pod sandbox exited"));
        }
        Ok(channel)
    }

    fn slot(&self, state: &Path) -> PathBuf {
        self.sandbox(state)
            .join("publish/members")
            .join(state.file_name().unwrap())
    }

    fn namespace(&self, kind: &str) -> io::Result<File> {
        let fd = File::open(format!("/proc/{}/ns/{kind}", self.process.pid))?;
        if !self.process.alive()? {
            return Err(error("Pod sandbox exited"));
        }
        Ok(fd)
    }

    fn in_mount_namespace<T>(&self, op: impl FnOnce() -> io::Result<T>) -> io::Result<T> {
        let original = File::open("/proc/thread-self/ns/mnt")?;
        let pod = self.namespace("mnt")?;
        move_into_thread_name_spaces(pod.as_fd(), Ns::MOUNT)?;
        let result = op();
        move_into_thread_name_spaces(original.as_fd(), Ns::MOUNT)?;
        result
    }

    pub(super) fn withdraw(&self, state: &Path) -> io::Result<()> {
        if !self.process.alive()? {
            return Ok(());
        }
        let slot = self.slot(state);
        let result = self.in_mount_namespace(|| {
            match unmount(&slot, UnmountFlags::DETACH) {
                Ok(()) | Err(Errno::INVAL) => (),
                Err(Errno::NOENT) => return Ok(()),
                Err(e) => return Err(e.into()),
            }
            fs::remove_dir(slot)
        });
        if result.is_err() && !self.process.alive()? {
            return Ok(());
        }
        result
    }

    pub(super) async fn supervise(
        &self,
        state: &Path,
        bundle: &Path,
        console: Option<&Path>,
    ) -> io::Result<u8> {
        let prepared = oci::prepare_resources(
            bundle,
            None,
            false,
            Some(&state.join("control")),
            Some((&self.sandbox, self.process.pid)),
        )?;
        let tree = stage(state, &prepared)?;
        let slot = self.slot(state);
        self.in_mount_namespace(|| {
            fs::create_dir(&slot)?;
            if let Err(e) = pod::attach(&tree, &slot) {
                fs::remove_dir(&slot)?;
                return Err(e);
            }
            Ok(())
        })?;
        drop(tree);
        let result = async {
            let net = self.namespace("net")?;
            move_into_thread_name_spaces(net.as_fd(), Ns::NETWORK)?;
            let channel = self.connect(state)?;
            release_startup_heap();
            exec::member(
                channel,
                state.file_name().unwrap().to_str().unwrap(),
                prepared.terminal,
                prepared.console_size,
                console,
            )
            .await
        }
        .await;
        self.withdraw(state)?;
        result
    }
}

/// Assemble a whole generation of exports in a private staging mount. The
/// sandbox sees all tags together in a single move_mount.
fn stage(state: &Path, prepared: &oci::Prepared) -> io::Result<OwnedFd> {
    // SAFETY: each member supervisor owns its single thread and filesystem context.
    unsafe { unshare_unsafe(UnshareFlags::NEWNS)? };
    mount_change("/", Propagation::REC | Propagation::PRIVATE)?;
    let stage = state.join("stage");
    fs::create_dir(&stage)?;
    mount(
        "tmpfs",
        &stage,
        "tmpfs",
        MountFlags::NOSUID | MountFlags::NODEV | MountFlags::NOEXEC,
        c"mode=0700",
    )?;
    for export in &prepared.manifest.exports {
        let fd = tree::detach(&export.source, export.read_only, export.recursive)?;
        let target = stage.join(&export.tag);
        if File::from(fd.try_clone()?).metadata()?.is_dir() {
            fs::create_dir(&target)?;
        } else {
            File::create_new(&target)?;
        }
        pod::attach(&fd, &target)?;
    }
    tree::detach(&stage, false, true)
}
