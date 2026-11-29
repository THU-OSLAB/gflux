//! Host control plane, owned by env, never compiled into Linux/R0.
//! Explicit exports only. virtiofsd remains the sole host file-service backend.
use crate::platform::process::{self as supervisor, OwnedChild};
use serde::Deserialize;
use std::collections::BTreeSet;
use std::ffi::CString;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read};
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, FileTypeExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const MANIFEST_LIMIT: u64 = 1024 * 1024;
const SOCKET_TIMEOUT: Duration = Duration::from_secs(10);

pub use crate::storage::{Cache, Export};

#[derive(Clone, Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Manifest {
    pub version: u32,
    pub exports: Vec<Export>,
    pub backend_cpu: Option<usize>,
}

fn invalid(message: impl Into<String>) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message.into())
}

pub fn authorized_source(path: &Path) -> io::Result<PathBuf> {
    let path = fs::canonicalize(path)?;
    if !path.is_dir()
        || ["/", "/proc", "/sys", "/dev"]
            .iter()
            .any(|root| path == Path::new(root))
    {
        return Err(invalid(format!(
            "refusing export source {}",
            path.display()
        )));
    }
    Ok(path)
}

impl Manifest {
    pub fn load(path: &Path) -> io::Result<Self> {
        let path = fs::canonicalize(path)?;
        let mut bytes = Vec::new();
        File::open(&path)?
            .take(MANIFEST_LIMIT + 1)
            .read_to_end(&mut bytes)?;
        if bytes.len() as u64 > MANIFEST_LIMIT {
            return Err(invalid("hostfs manifest exceeds 1 MiB"));
        }
        let mut manifest: Self = serde_json::from_slice(&bytes).map_err(invalid_json)?;
        manifest.validate()?;
        for export in &mut manifest.exports {
            export.source = authorized_source(&path.parent().unwrap().join(&export.source))?;
        }
        validate_cache_aliases(&manifest.exports)?;
        Ok(manifest)
    }

    pub fn validate(&self) -> io::Result<()> {
        self.validate_resources(gflux_abi::limits::MAX_PCI_DEVICES)
    }

    pub fn validate_resources(&self, limit: usize) -> io::Result<()> {
        if self.version != 1 || self.exports.is_empty() || self.exports.len() > limit {
            return Err(invalid(
                "hostfs requires version=1 and a bounded nonempty export list",
            ));
        }
        if self
            .backend_cpu
            .is_some_and(|cpu| cpu >= libc::CPU_SETSIZE as usize)
        {
            return Err(invalid("backend_cpu exceeds Linux CPU set capacity"));
        }
        let mut tags = BTreeSet::new();
        for export in &self.exports {
            if export.tag.is_empty()
                || export.tag.len() > 36
                || !export
                    .tag
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b"_-".contains(&b))
                || !tags.insert(&export.tag)
                || export.epoch == 0
            {
                return Err(invalid(
                    "export tags must be unique ASCII tokens (1..36 bytes), epoch nonzero",
                ));
            }
            if export.cache == Cache::Immutable && !export.read_only {
                return Err(invalid("immutable exports must be read_only"));
            }
        }
        Ok(())
    }

    pub fn check_cpus(&self, cpus: Option<&[usize]>) -> io::Result<()> {
        if let Some(cpus) = cpus {
            let backend = self.backend_cpu.ok_or_else(|| {
                invalid("pinned VMs require an explicit hostfs backend_cpu outside --host-cpus")
            })?;
            if cpus.contains(&backend) {
                return Err(invalid(
                    "hostfs backend_cpu must not overlap vCPU host CPUs",
                ));
            }
        }
        Ok(())
    }

    pub fn qemu_args(&self, runtime: &Path, memory: &str) -> Vec<String> {
        let mut args = vec![
            "-object".into(),
            format!("memory-backend-memfd,id=gflux-ram,size={memory},share=on"),
            "-numa".into(),
            "node,memdev=gflux-ram".into(),
        ];
        for (index, export) in self.exports.iter().enumerate() {
            args.extend([
                "-chardev".into(),
                format!(
                    "socket,id=gflux-fs-{index},path={}/fs-{index}.sock",
                    runtime.display()
                ),
                "-device".into(),
                format!(
                    "vhost-user-fs-pci,chardev=gflux-fs-{index},tag={},queue-size=128",
                    export.tag
                ),
            ]);
        }
        args
    }
}

/// Distinct FUSE devices have distinct page caches. A second export of the
/// same tree (or a subtree) can otherwise write behind a cached export's back.
/// Sources must be canonicalized first; hard-link aliases and outside writers
/// still require the caller's exclusive/immutable lifetime contract.
pub fn validate_cache_aliases(exports: &[Export]) -> io::Result<()> {
    for (index, left) in exports.iter().enumerate() {
        for right in &exports[index + 1..] {
            if (left.source.starts_with(&right.source) || right.source.starts_with(&left.source))
                && (left.cache != Cache::Mutable || right.cache != Cache::Mutable)
                && !(left.cache == Cache::Immutable
                    && right.cache == Cache::Immutable
                    && left.read_only
                    && right.read_only)
            {
                return Err(invalid(format!(
                    "cached exports {} and {} overlap; use disjoint trees or immutable read-only exports",
                    left.tag, right.tag
                )));
            }
        }
    }
    Ok(())
}

fn invalid_json(error: serde_json::Error) -> io::Error {
    invalid(format!("hostfs JSON: {error}"))
}

struct Backend {
    process: OwnedChild,
    tag: String,
    socket: PathBuf,
}

struct Backends {
    pub runtime: PathBuf,
    backends: Vec<Backend>,
    prepared: usize,
    manifest: Manifest,
}

impl Backends {
    pub fn start(manifest: &Manifest, executable: &Path, quiet: bool) -> io::Result<Self> {
        // Native host mount namespaces provide read-only enforcement independent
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
            backends: Vec::new(),
            prepared: 0,
            manifest: manifest.clone(),
        };
        for (index, export) in manifest.exports.iter().enumerate() {
            instance.start_one(export, index, manifest.backend_cpu, executable, quiet)?;
        }
        let deadline = Instant::now() + SOCKET_TIMEOUT;
        loop {
            supervisor::interrupted()?;
            instance.check()?;
            if instance.backends.iter().all(|backend| {
                fs::symlink_metadata(&backend.socket).is_ok_and(|meta| meta.file_type().is_socket())
            }) {
                return Ok(instance);
            }
            if Instant::now() >= deadline {
                return Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "virtiofsd socket readiness timed out",
                ));
            }
            // Do not connect a readiness probe: vhost-user consumes one client.
            thread::sleep(Duration::from_millis(10));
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
        // it only inside the child namespace (Linux >= 5.2). Not recursive:
        // nested host mounts are not implicitly authorized by this export.
        let tree_fd = unsafe {
            libc::syscall(
                libc::SYS_open_tree,
                source.as_raw_fd(),
                c"".as_ptr(),
                libc::OPEN_TREE_CLONE | libc::OPEN_TREE_CLOEXEC | libc::AT_EMPTY_PATH as u32,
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
                        std::ptr::null(),
                        c"/".as_ptr(),
                        std::ptr::null(),
                        libc::MS_REC | libc::MS_PRIVATE,
                        std::ptr::null(),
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
                    | libc::MS_NOSUID
                    | libc::MS_NODEV
                    | if readonly { libc::MS_RDONLY } else { 0 };
                if libc::mount(
                    std::ptr::null(),
                    target.as_ptr(),
                    std::ptr::null(),
                    flags,
                    std::ptr::null(),
                ) != 0
                {
                    return Err(io::Error::last_os_error());
                }
                if let Some(cpu) = cpu {
                    let mut mask: libc::cpu_set_t = std::mem::zeroed();
                    libc::CPU_SET(cpu, &mut mask);
                    if libc::sched_setaffinity(0, std::mem::size_of_val(&mask), &mask) != 0 {
                        return Err(io::Error::last_os_error());
                    }
                }
                Ok(())
            });
        }
        let process = OwnedChild::spawn(&mut command, true)?;
        if !quiet {
            eprintln!(
                "gflux-manager: export {} epoch={} source={} read_only={} cache={:?} backend_cpu={cpu:?}",
                export.tag,
                export.epoch,
                export.source.display(),
                export.read_only,
                export.cache
            );
        }
        self.backends.push(Backend {
            process,
            tag: export.tag.clone(),
            socket,
        });
        Ok(())
    }

    pub fn check(&mut self) -> io::Result<()> {
        for backend in &mut self.backends {
            if let Some(status) = backend.process.try_wait()? {
                return Err(io::Error::other(format!(
                    "virtiofsd export {} exited with {status}; logs in {}",
                    backend.tag,
                    self.runtime.display()
                )));
            }
        }
        Ok(())
    }
}

impl Drop for Backends {
    fn drop(&mut self) {
        // Caller must stop/reap QEMU first. Never recycle live guest buffers
        // based only on a failed backend or a reset timeout.
        for backend in &mut self.backends {
            backend.process.stop();
        }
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
    let path = std::env::temp_dir().join(format!("gflux-hostfs-{}-{nonce:x}", std::process::id()));
    fs::DirBuilder::new().mode(0o700).create(&path)?;
    Ok(path)
}

pub struct LinuxVirtioFs;

impl crate::storage::StorageBackend for LinuxVirtioFs {
    fn start(
        &self,
        request: crate::storage::StorageRequest<'_>,
    ) -> io::Result<Box<dyn crate::storage::StorageSession>> {
        let mut manifest = Manifest {
            version: 1,
            exports: request.exports.to_vec(),
            backend_cpu: request.backend_cpu,
        };
        manifest.validate()?;
        for export in &mut manifest.exports {
            export.source = authorized_source(&export.source)?;
        }
        validate_cache_aliases(&manifest.exports)?;
        Ok(Box::new(Backends::start(
            &manifest,
            request.executable,
            request.quiet,
        )?))
    }
}

impl crate::storage::StorageSession for Backends {
    fn runtime(&self) -> &Path {
        &self.runtime
    }
    fn qemu_args(&self, memory: &str) -> Vec<String> {
        self.manifest.qemu_args(&self.runtime, memory)
    }
    fn check(&mut self) -> io::Result<()> {
        self.check()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn rejects_ambient_host_roots() {
        for root in ["/", "/proc", "/sys", "/dev"] {
            assert!(authorized_source(Path::new(root)).is_err());
        }
    }
    fn parse(text: &str) -> Manifest {
        serde_json::from_str(text).unwrap()
    }
    #[test]
    fn defaults_are_readonly_uncached() {
        let manifest = parse(r#"{"version":1,"exports":[{"tag":"data","source":"data"}]}"#);
        manifest.validate().unwrap();
        assert!(manifest.exports[0].read_only);
        assert_eq!(manifest.exports[0].cache, Cache::Mutable);
    }
    #[test]
    fn cached_exports_cannot_have_writable_aliases() {
        let mut manifest = parse(
            r#"{"version":1,"exports":[
            {"tag":"a","source":"/data","cache":"exclusive"},
            {"tag":"b","source":"/data/child","read_only":false}
        ]}"#,
        );
        assert!(validate_cache_aliases(&manifest.exports).is_err());
        manifest.exports[1].source = "/data-other".into();
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
        manifest.exports[1].source = "/data".into();
        assert!(validate_cache_aliases(&manifest.exports).is_err());
        manifest.exports[0].cache = Cache::Mutable;
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
        for export in &mut manifest.exports {
            export.cache = Cache::Immutable;
            export.read_only = true;
        }
        assert!(validate_cache_aliases(&manifest.exports).is_ok());
    }
    #[test]
    fn denies_ambiguous_or_unsafe_policy() {
        for text in [
            r#"{"version":2,"exports":[{"tag":"x","source":"x"}]}"#,
            r#"{"version":1,"exports":[]}"#,
            r#"{"version":1,"exports":[{"tag":"x,driver=other","source":"x"}]}"#,
            r#"{"version":1,"exports":[{"tag":"x","source":"x","cache":"immutable","read_only":false}]}"#,
            r#"{"version":1,"exports":[{"tag":"x","source":"x"},{"tag":"x","source":"y"}]}"#,
        ] {
            assert!(parse(text).validate().is_err());
        }
        assert!(
            serde_json::from_str::<Manifest>(r#"{"version":1,"exports":[],"sandbox":"none"}"#)
                .is_err()
        );
    }
    #[test]
    fn separates_backend_and_vcpus() {
        let mut manifest = parse(r#"{"version":1,"exports":[{"tag":"x","source":"x"}]}"#);
        assert!(manifest.check_cpus(Some(&[2, 3])).is_err());
        manifest.backend_cpu = Some(2);
        assert!(manifest.check_cpus(Some(&[2, 3])).is_err());
        manifest.backend_cpu = Some(0);
        manifest.check_cpus(Some(&[2, 3])).unwrap();
        let args = manifest.qemu_args(Path::new("/tmp/test"), "256M");
        assert!(args.iter().any(|arg| arg.contains("memory-backend-memfd")));
        assert!(args.iter().any(|arg| arg.contains("tag=x")));
    }
}
