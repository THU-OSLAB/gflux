//! Linux guest cgroup placement and cleanup for host processes.
use serde::{Deserialize, Serialize};
use std::ffi::{CStr, CString};
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Component, Path, PathBuf};
use std::process::Command;

const MOUNT: &str = "/sys/fs/cgroup";
const RECORD: &str = "cgroups.json";

fn root() -> io::Result<File> {
    let dir = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_DIRECTORY)
        .open(MOUNT)?;
    let mut stat = std::mem::MaybeUninit::uninit();
    // SAFETY: fstatfs initializes stat on success.
    if unsafe { libc::fstatfs(dir.as_raw_fd(), stat.as_mut_ptr()) } < 0 {
        return Err(io::Error::last_os_error());
    }
    if unsafe { stat.assume_init().f_type } != libc::CGROUP2_SUPER_MAGIC {
        return Err(io::Error::other("cgroupsPath requires a cgroup v2 mount"));
    }
    Ok(dir)
}

fn relative(path: &Path) -> io::Result<PathBuf> {
    let mut result = PathBuf::new();
    for component in path.components() {
        match component {
            Component::Normal(n) => result.push(n),
            Component::RootDir | Component::CurDir => (),
            _ => return Err(io::Error::other("invalid OCI cgroup path")),
        }
    }
    if result.as_os_str().is_empty() {
        return Err(io::Error::other("empty OCI cgroup path"));
    }
    Ok(result)
}

fn open_at(parent: &File, name: &CStr, flags: i32) -> io::Result<File> {
    let fd = unsafe {
        libc::openat(
            parent.as_raw_fd(),
            name.as_ptr(),
            flags | libc::O_CLOEXEC | libc::O_NOFOLLOW,
        )
    };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: openat transferred a new descriptor.
    Ok(unsafe { File::from_raw_fd(fd) })
}

#[derive(Clone, Serialize, Deserialize)]
struct Created {
    path: PathBuf,
    dev: u64,
    ino: u64,
}

/// Membership uses an open cgroup.procs descriptor so a renamed path cannot
/// redirect the child between preparing the cgroup and spawning the process.
pub struct Placement {
    membership: File,
    created: Vec<Created>,
}

impl Placement {
    /// Create the container cgroup below a delegated hierarchy. Enable the CPU
    /// controller in intermediate groups created here. An existing leaf can
    /// be joined if its weight already matches the requested policy.
    pub fn prepare(path: &Path, cpu_weight: Option<u32>) -> io::Result<Self> {
        let path = relative(path)?;
        let mut parent = root()?;
        let mut prefix = PathBuf::new();
        let mut created = Vec::new();
        let result = (|| {
            for part in path.iter() {
                prefix.push(part);
                let name = CString::new(part.as_encoded_bytes())?;
                let fresh = unsafe { libc::mkdirat(parent.as_raw_fd(), name.as_ptr(), 0o755) } == 0;
                if !fresh {
                    let err = io::Error::last_os_error();
                    if err.kind() != io::ErrorKind::AlreadyExists {
                        return Err(err);
                    }
                }
                parent = open_at(&parent, &name, libc::O_DIRECTORY | libc::O_RDONLY)?;
                if fresh {
                    let meta = parent.metadata()?;
                    created.push(Created {
                        path: prefix.clone(),
                        dev: meta.dev(),
                        ino: meta.ino(),
                    });
                    if cpu_weight.is_some() && prefix != path {
                        open_at(&parent, c"cgroup.subtree_control", libc::O_WRONLY)?
                            .write_all(b"+cpu")?;
                    }
                }
            }
            if let Some(weight) = cpu_weight {
                let value = weight.to_string();
                if created.last().is_some_and(|node| node.path == path) {
                    open_at(&parent, c"cpu.weight", libc::O_WRONLY)?.write_all(value.as_bytes())?;
                } else {
                    let mut current = String::new();
                    open_at(&parent, c"cpu.weight", libc::O_RDONLY)?
                        .read_to_string(&mut current)?;
                    if current.trim() != value {
                        return Err(io::Error::other(
                            "existing cgroup has a different CPU weight",
                        ));
                    }
                }
            }
            open_at(&parent, c"cgroup.procs", libc::O_WRONLY)
        })();
        match result {
            Ok(membership) => Ok(Self {
                membership,
                created,
            }),
            Err(err) => {
                remove_owned(&created)?;
                Err(err)
            }
        }
    }

    /// The detached supervisor joins before spawning its host process. The runtime
    /// CLI retains the ownership record until both processes have exited.
    pub fn enter_supervisor(&mut self, state: &Path) -> io::Result<()> {
        let temp = state.join("cgroups.tmp");
        let record = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&temp)?;
        serde_json::to_writer(&record, &self.created)?;
        record.sync_all()?;
        fs::rename(temp, state.join(RECORD))?;
        self.membership.write_all(b"0")?;
        self.created.clear();
        Ok(())
    }

    /// Foreground callers stay in their existing cgroup.
    pub fn place_child(&self, command: &mut Command) -> io::Result<()> {
        let fd = self.membership.try_clone()?;
        // SAFETY: the closure retains fd through spawn and calls only write
        // between fork and exec. "0" moves the calling child, including its threads.
        unsafe {
            command.pre_exec(move || {
                if libc::write(fd.as_raw_fd(), b"0".as_ptr().cast(), 1) != 1 {
                    return Err(io::Error::last_os_error());
                }
                Ok(())
            });
        }
        Ok(())
    }
}

fn remove_owned(nodes: &[Created]) -> io::Result<Vec<Created>> {
    let mut busy = Vec::new();
    for node in nodes.iter().rev() {
        let rel = relative(&node.path)?;
        let mut parent = root()?;
        let result = (|| {
            for part in rel.parent().unwrap().iter() {
                parent = open_at(
                    &parent,
                    &CString::new(part.as_encoded_bytes())?,
                    libc::O_DIRECTORY | libc::O_RDONLY,
                )?;
            }
            let name = CString::new(rel.file_name().unwrap().as_encoded_bytes())?;
            let dir = open_at(&parent, &name, libc::O_DIRECTORY | libc::O_RDONLY)?;
            let m = dir.metadata()?;
            if (m.dev(), m.ino()) != (node.dev, node.ino) {
                return Ok(());
            }
            if unsafe { libc::unlinkat(parent.as_raw_fd(), name.as_ptr(), libc::AT_REMOVEDIR) } != 0
            {
                return Err(io::Error::last_os_error());
            }
            Ok(())
        })();
        if let Err(e) = result {
            match e.raw_os_error() {
                Some(libc::ENOENT) => (),
                Some(libc::ENOTEMPTY | libc::EBUSY) => busy.push(node.clone()),
                _ => return Err(e),
            }
        }
    }
    busy.reverse();
    Ok(busy)
}

impl Drop for Placement {
    fn drop(&mut self) {
        if let Err(e) = remove_owned(&self.created) {
            eprintln!("gflux-manager: cgroup cleanup: {e}");
        }
    }
}

/// Serialize creation and reclamation within one OCI runtime state root.
pub fn lock_state_root(state: &Path) -> io::Result<File> {
    let root = File::open(
        state
            .parent()
            .ok_or_else(|| io::Error::other("missing runtime root"))?,
    )?;
    if unsafe { libc::flock(root.as_raw_fd(), libc::LOCK_EX) } != 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(root)
}

fn records(path: &Path) -> io::Result<Vec<Created>> {
    match File::open(path) {
        Ok(fd) => Ok(serde_json::from_reader(fd)?),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(e) => Err(e),
    }
}

/// Keep busy runtime-created ancestors for the last container sharing them.
/// The '+' in the journal name is outside the container ID alphabet.
pub fn cleanup(state: &Path) -> io::Result<()> {
    let _lock = lock_state_root(state)?;
    let root = state.parent().unwrap();
    let journal = root.join(".cgroups+retired");
    let mut nodes = records(&journal)?;
    nodes.extend(records(&state.join(RECORD))?);
    nodes.sort_by(|a, b| {
        (a.path.components().count(), &a.path, a.dev, a.ino).cmp(&(
            b.path.components().count(),
            &b.path,
            b.dev,
            b.ino,
        ))
    });
    nodes.dedup_by(|a, b| a.path == b.path && a.dev == b.dev && a.ino == b.ino);
    let mut busy = remove_owned(&nodes)?;
    // A killed host thread can already be a zombie while cgroup v2 is finishing
    // task teardown. Give the kernel a bounded interval before journaling
    // directories still owned by a live sibling.
    let until = std::time::Instant::now() + std::time::Duration::from_millis(250);
    while !busy.is_empty() && std::time::Instant::now() < until {
        std::thread::sleep(std::time::Duration::from_millis(10));
        busy = remove_owned(&busy)?;
    }
    if !busy.is_empty() {
        let temp = root.join(".cgroups+retired.tmp");
        let fd = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .custom_flags(libc::O_NOFOLLOW)
            .mode(0o600)
            .open(&temp)?;
        serde_json::to_writer(&fd, &busy)?;
        fd.sync_all()?;
        fs::rename(temp, journal)?;
    } else if journal.try_exists()? {
        fs::remove_file(journal)?;
    }
    Ok(())
}
