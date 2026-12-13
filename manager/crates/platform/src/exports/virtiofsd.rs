//! Host virtiofsd supervision and QEMU wiring.
use std::ffi::CString;
use std::fs::{self, OpenOptions};
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, FileTypeExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use std::{env, process};

use rustix::fs::{CWD, OFlags};
use rustix::mount::{
    MountFlags, MountPropagationFlags, MoveMountFlags, OpenTreeFlags, mount_change, mount_remount,
    move_mount, open_tree,
};
use rustix::process::geteuid;
use rustix::thread::{UnshareFlags, unshare_unsafe};

use tokio::time::{Instant, timeout_at};

use crate::exports::{Cache, Export, Manifest};
use crate::process::OwnedChild;
use crate::watch::Watcher;

const SOCKET_TIMEOUT: Duration = Duration::from_secs(10);

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

struct ExportDaemon {
    process: OwnedChild,
    tag: String,
    socket: PathBuf,
}

pub struct VirtiofsSession {
    pub runtime: PathBuf,
    daemons: Vec<ExportDaemon>,
    prepared: usize,
    manifest: Manifest,
}

impl VirtiofsSession {
    pub async fn start(manifest: &Manifest, executable: &Path, quiet: bool) -> io::Result<Self> {
        // Host mount namespaces provide read-only enforcement independent
        // of guest mount flags. No sandbox=none or silent writable fallback.
        if geteuid().as_raw() != 0 {
            return Err(invalid(
                "hostfs mount isolation currently requires root/CAP_SYS_ADMIN",
            ));
        }
        let runtime = private_runtime()?;
        if !quiet {
            eprintln!(
                "gflux-manager: hostfs runtime {} (identity UID/GID mapping)",
                runtime.display()
            );
        }
        let mut instance = Self {
            runtime,
            daemons: Vec::new(),
            prepared: 0,
            manifest: manifest.clone(),
        };
        for (index, export) in manifest.exports.iter().enumerate() {
            instance.start_one(export, index, manifest.host_cpu, executable, quiet)?;
        }
        let watcher = Watcher::new(&[instance.runtime.as_path()])?;
        let deadline = Instant::now() + SOCKET_TIMEOUT;
        loop {
            instance.check()?;
            if instance.daemons.iter().all(|daemon| {
                fs::symlink_metadata(&daemon.socket).is_ok_and(|meta| meta.file_type().is_socket())
            }) {
                return Ok(instance);
            }
            // Do not connect a readiness probe: vhost-user consumes one client.
            match timeout_at(deadline, watcher.changed()).await {
                Ok(result) => result?,
                Err(_) => {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "virtiofsd socket readiness timed out",
                    ));
                }
            }
        }
    }

    fn start_one(
        &mut self,
        export: &Export,
        index: usize,
        cpu: Option<usize>,
        executable: &Path,
        quiet: bool,
    ) -> io::Result<()> {
        let source = OpenOptions::new()
            .read(true)
            .custom_flags((OFlags::PATH | OFlags::DIRECTORY | OFlags::NOFOLLOW).bits() as i32)
            .open(&export.source)?;
        // A /proc/self/fd path refers to the old namespace's mount after
        // unshare. Clone a detached mount from the pinned inode, then attach
        // it only inside the child namespace (Linux >= 5.2).
        let recursive = export.recursive;
        let flags = OpenTreeFlags::OPEN_TREE_CLONE
            | OpenTreeFlags::OPEN_TREE_CLOEXEC
            | OpenTreeFlags::AT_EMPTY_PATH
            | if recursive {
                OpenTreeFlags::AT_RECURSIVE
            } else {
                OpenTreeFlags::empty()
            };
        let tree = open_tree(&source, c"", flags)?;
        let mountpoint = self.runtime.join(format!("export-{index}"));
        fs::create_dir(&mountpoint)?;
        self.prepared = index + 1;
        let socket = self.runtime.join(format!("fs-{index}.sock"));
        let log = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(self.runtime.join(format!("fs-{index}.log")))?;
        let mut command = Command::new(executable);
        command
            .args([
                "--shared-dir".as_ref(),
                mountpoint.as_os_str(),
                "--socket-path".as_ref(),
                socket.as_os_str(),
            ])
            .args([
                "--sandbox",
                "namespace",
                "--seccomp",
                "kill",
                "--cache",
                match export.cache {
                    Cache::Mutable => "never",
                    Cache::Exclusive => "auto",
                    Cache::Immutable => "always",
                },
            ])
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(log);
        let target = CString::new(mountpoint.as_os_str().as_bytes())
            .map_err(|_| invalid("NUL in runtime path"))?;
        let readonly = export.read_only;
        let hook = move || -> io::Result<()> {
            // Only async-signal-safe syscalls here. The detached mount FD
            // stays open until spawn returns, then closes on exec.
            // SAFETY: this forked child is single-threaded and only unshares
            // its mount namespace; no descriptor table is shared.
            unsafe {
                unshare_unsafe(UnshareFlags::NEWNS)?;
            }
            mount_change(
                c"/",
                MountPropagationFlags::REC | MountPropagationFlags::PRIVATE,
            )?;
            // Deliberately not recursive: nested host mounts are not
            // implicitly authorized by an exported directory.
            move_mount(
                &tree,
                c"",
                CWD,
                target.as_c_str(),
                MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH,
            )?;
            let flags = MountFlags::BIND
                | if recursive {
                    MountFlags::REC
                } else {
                    MountFlags::empty()
                }
                | MountFlags::NOSUID
                | MountFlags::NODEV
                | if readonly {
                    MountFlags::RDONLY
                } else {
                    MountFlags::empty()
                };
            mount_remount(target.as_c_str(), flags, c"")?;
            if let Some(cpu) = cpu {
                crate::pin_thread(0, cpu)?;
            }
            Ok(())
        };
        // SAFETY: the hook runs in the forked child before exec and performs
        // only async-signal-safe syscalls on descriptors and names kept alive
        // by this closure.
        unsafe {
            command.pre_exec(hook);
        }
        let process = OwnedChild::spawn(&mut command, true)?;
        if !quiet {
            eprintln!(
                "gflux-manager: export {} epoch={} source={} read_only={} cache={:?} host_cpu={cpu:?}",
                export.tag,
                export.epoch,
                export.source.display(),
                export.read_only,
                export.cache
            );
        }
        self.daemons.push(ExportDaemon {
            process,
            tag: export.tag.clone(),
            socket,
        });
        Ok(())
    }

    pub fn runtime(&self) -> &Path {
        &self.runtime
    }

    pub fn qemu_args(&self, memory: &str) -> Vec<String> {
        self.manifest.qemu_args(&self.runtime, memory)
    }

    pub async fn shutdown(&mut self) {
        for daemon in &mut self.daemons {
            daemon.process.stop().await;
        }
    }

    pub fn check(&mut self) -> io::Result<()> {
        for daemon in &mut self.daemons {
            if let Some(status) = daemon.process.try_wait()? {
                return Err(io::Error::other(format!(
                    "virtiofsd export {} exited with {status}; logs in {}",
                    daemon.tag,
                    self.runtime.display()
                )));
            }
        }
        Ok(())
    }
}

impl Drop for VirtiofsSession {
    fn drop(&mut self) {
        // Caller must stop/reap QEMU first. Never recycle live guest buffers
        // based only on a failed daemon or a reset timeout.
        // OwnedChild::drop terminates and reaps each daemon before cleanup.
        self.daemons.clear();
        // Logs stay for diagnosis. Remove only our exact sockets/mountpoints.
        for index in 0..self.prepared {
            let _ = fs::remove_file(self.runtime.join(format!("fs-{index}.sock")));
            let _ = fs::remove_file(self.runtime.join(format!("fs-{index}.sock.pid")));
            let _ = fs::remove_dir(self.runtime.join(format!("export-{index}")));
        }
    }
}

fn private_runtime() -> io::Result<PathBuf> {
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    let path = env::temp_dir().join(format!("gflux-hostfs-{}-{nonce:x}", process::id()));
    fs::DirBuilder::new().mode(0o700).create(&path)?;
    Ok(path)
}
