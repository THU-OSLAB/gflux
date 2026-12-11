//! Host virtiofsd supervision and QEMU wiring.
use std::ffi::CString;
use std::fs::{self, File, OpenOptions};
use std::io;
use std::mem::{size_of_val, zeroed};
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, FileTypeExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::ptr::null;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use std::{env, process};

use async_trait::async_trait;
use tokio::time::{Instant, timeout_at};

use crate::exports::{Cache, Export, Manifest, StorageProvider, StorageRequest, StorageSession};
use crate::process::{ManagedProcess, OwnedChild};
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

struct VirtiofsSession {
    pub runtime: PathBuf,
    daemons: Vec<ExportDaemon>,
    prepared: usize,
    manifest: Manifest,
}

impl VirtiofsSession {
    pub async fn start(manifest: &Manifest, executable: &Path, quiet: bool) -> io::Result<Self> {
        // Host mount namespaces provide read-only enforcement independent
        // of guest mount flags. No sandbox=none or silent writable fallback.
        if unsafe { libc::geteuid() } != 0 {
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
            .custom_flags(libc::O_PATH | libc::O_DIRECTORY | libc::O_NOFOLLOW)
            .open(&export.source)?;
        // A /proc/self/fd path refers to the old namespace's mount after
        // unshare. Clone a detached mount from the pinned inode, then attach
        // it only inside the child namespace (Linux >= 5.2).
        let recursive = export.recursive;
        let tree_fd = unsafe {
            libc::syscall(
                libc::SYS_open_tree,
                source.as_raw_fd(),
                c"".as_ptr(),
                libc::OPEN_TREE_CLONE
                    | libc::OPEN_TREE_CLOEXEC
                    | libc::AT_EMPTY_PATH as u32
                    | if recursive {
                        libc::AT_RECURSIVE as u32
                    } else {
                        0
                    },
            )
        };
        if tree_fd < 0 {
            return Err(io::Error::last_os_error());
        }
        let tree = unsafe { File::from_raw_fd(tree_fd as i32) };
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
        let tree_fd = tree.as_raw_fd();
        let target = CString::new(mountpoint.as_os_str().as_bytes())
            .map_err(|_| invalid("NUL in runtime path"))?;
        let readonly = export.read_only;
        unsafe {
            command.pre_exec(move || {
                // Only async-signal-safe syscalls here. The detached mount FD
                // stays open until spawn returns, then closes on exec.
                if libc::unshare(libc::CLONE_NEWNS) != 0
                    || libc::mount(
                        null(),
                        c"/".as_ptr(),
                        null(),
                        libc::MS_REC | libc::MS_PRIVATE,
                        null(),
                    ) != 0
                {
                    return Err(io::Error::last_os_error());
                }
                // Deliberately not recursive: nested host mounts are not
                // implicitly authorized by an exported directory.
                if libc::syscall(
                    libc::SYS_move_mount,
                    tree_fd,
                    c"".as_ptr(),
                    libc::AT_FDCWD,
                    target.as_ptr(),
                    libc::MOVE_MOUNT_F_EMPTY_PATH,
                ) != 0
                {
                    return Err(io::Error::last_os_error());
                }
                let flags = libc::MS_BIND
                    | libc::MS_REMOUNT
                    | if recursive { libc::MS_REC } else { 0 }
                    | libc::MS_NOSUID
                    | libc::MS_NODEV
                    | if readonly { libc::MS_RDONLY } else { 0 };
                if libc::mount(null(), target.as_ptr(), null(), flags, null()) != 0 {
                    return Err(io::Error::last_os_error());
                }
                if let Some(cpu) = cpu {
                    let mut mask: libc::cpu_set_t = zeroed();
                    libc::CPU_SET(cpu, &mut mask);
                    if libc::sched_setaffinity(0, size_of_val(&mask), &mask) != 0 {
                        return Err(io::Error::last_os_error());
                    }
                }
                Ok(())
            });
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

pub struct VirtioFs;

#[async_trait]
impl StorageProvider for VirtioFs {
    async fn start(&self, request: StorageRequest<'_>) -> io::Result<Box<dyn StorageSession>> {
        let manifest = Manifest {
            version: 1,
            exports: request.exports.to_vec(),
            host_cpu: request.host_cpu,
        };
        Ok(Box::new(
            VirtiofsSession::start(&manifest, request.executable, request.quiet).await?,
        ))
    }
}

#[async_trait]
impl StorageSession for VirtiofsSession {
    fn runtime(&self) -> &Path {
        &self.runtime
    }
    fn qemu_args(&self, memory: &str) -> Vec<String> {
        self.manifest.qemu_args(&self.runtime, memory)
    }
    fn check(&mut self) -> io::Result<()> {
        self.check()
    }
    async fn shutdown(&mut self) {
        for daemon in &mut self.daemons {
            daemon.process.stop().await;
        }
    }
}
