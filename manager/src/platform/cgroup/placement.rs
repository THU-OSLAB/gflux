//! Cgroup v2 placement and cleanup for container host processes.
use serde::{Deserialize, Serialize};
use std::ffi::{CStr, CString};
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Component, Path, PathBuf};
use std::process::Command;

use rustix::fs::{
    AtFlags, FlockOperation, Mode, OFlags, flock, fstatfs, mkdirat, openat, unlinkat,
};
use rustix::io::{Errno, write};

use crate::platform::fs::{atomic_write, inode_id};

const MOUNT: &str = "/sys/fs/cgroup";
const RECORD: &str = "cgroups.json";
const RETIRED_JOURNAL: &str = ".cgroups+retired";

fn root() -> io::Result<File> {
    let dir = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_DIRECTORY)
        .open(MOUNT)?;
    if fstatfs(&dir)?.f_type as u64 != libc::CGROUP2_SUPER_MAGIC as u64 {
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
            _ => {
                return Err(io::Error::other(format!(
                    "invalid OCI cgroup path {}",
                    path.display()
                )));
            }
        }
    }
    if result.as_os_str().is_empty() {
        return Err(io::Error::other("empty OCI cgroup path"));
    }
    Ok(result)
}

fn open_at(parent: &File, name: &CStr, flags: OFlags) -> io::Result<File> {
    Ok(File::from(openat(
        parent,
        name,
        flags | OFlags::CLOEXEC | OFlags::NOFOLLOW,
        Mode::empty(),
    )?))
}

#[derive(Clone, Serialize, Deserialize)]
struct Created {
    path: PathBuf,
    dev: u64,
    ino: u64,
}

/// Membership uses an open `cgroup.procs` descriptor so a renamed path cannot
/// redirect the child between preparing the cgroup and spawning the process.
pub(crate) struct Placement {
    membership: File,
    created: Vec<Created>,
}

impl Placement {
    /// Create the container cgroup below `/sys/fs/cgroup`. Enable the CPU
    /// controller in intermediate groups when a CPU weight is requested. An
    /// existing leaf can be joined if its weight already matches the requested
    /// policy.
    ///
    /// With an OCI state directory, journal each owned node and move the
    /// supervisor into the leaf before returning. Foreground callers pass `None`.
    pub(crate) fn prepare(
        path: &Path,
        cpu_weight: Option<u32>,
        state: Option<&Path>,
    ) -> io::Result<Self> {
        Self::prepare_under(root, path, cpu_weight, state)
    }

    fn prepare_under(
        open_root: impl Fn() -> io::Result<File>,
        path: &Path,
        cpu_weight: Option<u32>,
        state: Option<&Path>,
    ) -> io::Result<Self> {
        let _lock = state.map(lock_state_root).transpose()?;
        let path = relative(path)?;
        let mut parent = open_root()?;
        let mut prefix = PathBuf::new();
        let mut created = Vec::new();
        let result = (|| {
            for part in path.iter() {
                prefix.push(part);
                let name = CString::new(part.as_encoded_bytes())?;
                let fresh = match mkdirat(&parent, &name, Mode::from_raw_mode(0o755)) {
                    Ok(()) => true,
                    Err(Errno::EXIST) => false,
                    Err(error) => return Err(error.into()),
                };
                parent = open_at(&parent, &name, OFlags::DIRECTORY | OFlags::RDONLY)?;
                if fresh {
                    let (dev, ino) = inode_id(&parent.metadata()?);
                    created.push(Created {
                        path: prefix.clone(),
                        dev,
                        ino,
                    });
                    // A supervisor may die while configuring controllers or
                    // creating a deeper leaf. Record ownership before either.
                    if let Some(state) = state {
                        let bytes = serde_json::to_vec(&created)?;
                        atomic_write(&state.join(RECORD), 0o600, &bytes, true)?;
                    }
                }
                if cpu_weight.is_some() && prefix != path {
                    let mut enabled = String::new();
                    open_at(&parent, c"cgroup.subtree_control", OFlags::RDONLY)?
                        .read_to_string(&mut enabled)?;
                    if !enabled.split_whitespace().any(|c| c == "cpu") {
                        open_at(&parent, c"cgroup.subtree_control", OFlags::WRONLY)?
                            .write_all(b"+cpu")?;
                    }
                }
            }
            if let Some(weight) = cpu_weight {
                let value = weight.to_string();
                if created.last().is_some_and(|node| node.path == path) {
                    open_at(&parent, c"cpu.weight", OFlags::WRONLY)?.write_all(value.as_bytes())?;
                } else {
                    let mut current = String::new();
                    open_at(&parent, c"cpu.weight", OFlags::RDONLY)?
                        .read_to_string(&mut current)?;
                    if current.trim() != value {
                        return Err(io::Error::other(format!(
                            "existing cgroup has a different CPU weight (found {}, requested {value})",
                            current.trim()
                        )));
                    }
                }
            }
            let mut membership = open_at(&parent, c"cgroup.procs", OFlags::WRONLY)?;
            if state.is_some() {
                membership.write_all(b"0")?;
                // The runtime CLI now owns cleanup after both processes exit.
                created.clear();
            }
            Ok(membership)
        })();
        match result {
            Ok(membership) => Ok(Self {
                membership,
                created,
            }),
            Err(err) => {
                if let Err(cleanup) = remove_owned_under(&open_root, &created) {
                    return Err(io::Error::new(
                        err.kind(),
                        format!("{err}; cgroup rollback failed: {cleanup}"),
                    ));
                }
                Err(err)
            }
        }
    }

    /// Move the spawned child into the prepared cgroup; foreground callers stay
    /// in their existing cgroup.
    pub(crate) fn place_child(&self, command: &mut Command) -> io::Result<()> {
        let fd = self.membership.try_clone()?;
        let hook = move || -> io::Result<()> {
            if write(&fd, b"0")? != 1 {
                return Err(io::Error::from(io::ErrorKind::WriteZero));
            }
            Ok(())
        };
        // SAFETY: the hook retains fd through spawn and performs only write,
        // which is async-signal-safe, between fork and exec. "0" moves the
        // calling child, including its threads.
        unsafe {
            command.pre_exec(hook);
        }
        Ok(())
    }
}

fn remove_owned(nodes: &[Created]) -> io::Result<Vec<Created>> {
    remove_owned_under(root, nodes)
}

fn remove_owned_under(
    open_root: impl Fn() -> io::Result<File>,
    nodes: &[Created],
) -> io::Result<Vec<Created>> {
    let mut busy = Vec::new();
    for node in nodes.iter().rev() {
        let rel = relative(&node.path)?;
        let mut parent = open_root()?;
        let result: io::Result<()> = (|| {
            for part in rel.parent().unwrap().iter() {
                parent = open_at(
                    &parent,
                    &CString::new(part.as_encoded_bytes())?,
                    OFlags::DIRECTORY | OFlags::RDONLY,
                )?;
            }
            let name = CString::new(rel.file_name().unwrap().as_encoded_bytes())?;
            let dir = open_at(&parent, &name, OFlags::DIRECTORY | OFlags::RDONLY)?;
            if inode_id(&dir.metadata()?) != (node.dev, node.ino) {
                return Ok(());
            }
            unlinkat(&parent, &name, AtFlags::REMOVEDIR)?;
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
pub(crate) fn lock_state_root(state: &Path) -> io::Result<File> {
    let root = File::open(
        state
            .parent()
            .ok_or_else(|| io::Error::other("missing runtime root"))?,
    )?;
    flock(&root, FlockOperation::LockExclusive)?;
    Ok(root)
}

fn records(path: &Path) -> io::Result<Vec<Created>> {
    match File::open(path) {
        Ok(fd) => Ok(serde_json::from_reader(fd)?),
        Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(Vec::new()),
        Err(e) => Err(e),
    }
}

#[derive(Serialize, Deserialize)]
struct Retired {
    boot_id: String,
    nodes: Vec<Created>,
}

impl Retired {
    fn read(path: &Path) -> io::Result<Option<Self>> {
        match File::open(path) {
            Ok(fd) => Ok(Some(serde_json::from_reader(fd)?)),
            Err(e) if e.kind() == io::ErrorKind::NotFound => Ok(None),
            Err(e) => Err(e),
        }
    }
}

/// Discard a prior boot's journal and any unpublished temporary files.
/// The caller holds the state root lock across journal access.
pub(crate) fn discard_previous(root: &Path, boot: &str) -> io::Result<()> {
    let path = root.join(RETIRED_JOURNAL);
    if Retired::read(&path)?.is_some_and(|r| r.boot_id != boot) {
        fs::remove_file(path)?;
    }
    for entry in fs::read_dir(root)? {
        let entry = entry?;
        if let Some(name) = entry.file_name().to_str()
            && (name == ".cgroups+retired.tmp" || name.starts_with("..cgroups+retired+tmp."))
        {
            fs::remove_file(entry.path())?;
        }
    }
    Ok(())
}

/// Keep busy runtime-created ancestors for the last container sharing them.
/// The '+' in the journal name is outside the container ID alphabet.
pub(crate) fn cleanup(state: &Path, boot: &str) -> io::Result<()> {
    let root_lock = lock_state_root(state)?;
    let root = state.parent().unwrap();
    let journal = root.join(RETIRED_JOURNAL);
    let mut nodes = Retired::read(&journal)?
        .filter(|r| r.boot_id == boot)
        .map(|r| r.nodes)
        .unwrap_or_default();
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
        let bytes = serde_json::to_vec(&Retired {
            boot_id: boot.to_owned(),
            nodes: busy,
        })?;
        atomic_write(&journal, 0o600, &bytes, true)?;
        root_lock.sync_all()?;
    } else if journal.try_exists()? {
        fs::remove_file(journal)?;
        root_lock.sync_all()?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;
    use std::sync::atomic::{AtomicUsize, Ordering};

    static NEXT: AtomicUsize = AtomicUsize::new(0);

    struct MockCgroupTree(PathBuf);

    impl MockCgroupTree {
        fn new() -> Self {
            let dir = std::env::temp_dir().join(format!(
                "gflux-cgroup-test-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::create_dir(&dir).unwrap();
            Self(dir)
        }

        fn open(&self) -> io::Result<File> {
            OpenOptions::new()
                .read(true)
                .custom_flags(libc::O_NOFOLLOW | libc::O_DIRECTORY)
                .open(&self.0)
        }
    }

    impl Drop for MockCgroupTree {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn enables_cpu_controller_on_preexisting_intermediate_cgroup() {
        let tree = MockCgroupTree::new();
        let parent = tree.0.join("slice");
        let leaf = parent.join("container");
        fs::create_dir_all(&leaf).unwrap();
        let subtree = parent.join("cgroup.subtree_control");
        fs::write(&subtree, "").unwrap();
        fs::write(leaf.join("cpu.weight"), "250\n").unwrap();
        fs::write(leaf.join("cgroup.procs"), "").unwrap();

        let placement = Placement::prepare_under(
            || tree.open(),
            Path::new("/slice/container"),
            Some(250),
            None,
        )
        .unwrap();
        assert_eq!(fs::read_to_string(&subtree).unwrap(), "+cpu");
        drop(placement);

        // When cpu is already enabled, subtree_control is not rewritten.
        fs::write(&subtree, "cpu memory\n").unwrap();
        fs::set_permissions(&subtree, fs::Permissions::from_mode(0o444)).unwrap();
        let placement = Placement::prepare_under(
            || tree.open(),
            Path::new("/slice/container"),
            Some(250),
            None,
        )
        .unwrap();
        assert_eq!(fs::read_to_string(&subtree).unwrap(), "cpu memory\n");
        drop(placement);

        // A pre-existing leaf with a different CPU weight is rejected.
        let err = Placement::prepare_under(
            || tree.open(),
            Path::new("/slice/container"),
            Some(500),
            None,
        )
        .err()
        .expect("mismatched cpu.weight must fail");
        assert!(
            err.to_string()
                .contains("existing cgroup has a different CPU weight"),
            "{err}"
        );
        // Restore writable mode so Drop cleanup succeeds under non-root too.
        let _ = fs::set_permissions(&subtree, fs::Permissions::from_mode(0o644));
    }
}
