//! Resources of one OCI member inside its Pod guest.
use crate::{cgroup, mount};
use gflux_abi::boot::CgroupResources;
use gflux_abi::boot::control::POD_MOUNT;
use rustix::fs::CWD;
use rustix::mount::{MountAttrFlags, MoveMountFlags, OpenTreeFlags, move_mount, open_tree};
use std::ffi::CStr;
use std::fs::{self, File};
use std::io::{self, Read, Seek};
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::{Path, PathBuf};

/// Return the published Pod export directory for validated member `id`.
pub(crate) fn exports(id: &str) -> io::Result<PathBuf> {
    if !gflux_abi::agent::valid_id(id) {
        return Err(io::Error::other("invalid member ID"));
    }
    Ok(Path::new(POD_MOUNT).join("members").join(id))
}

/// Clone an admitted subtree in the guest, set VFS flags before publishing it,
/// and attach it at the already resolved mountpoint.
pub(crate) fn bind(root: &Path, tag: &str, target: &CStr, flags: u64) -> io::Result<()> {
    if !gflux_abi::agent::valid_id(tag) {
        return Err(io::Error::other("invalid member export tag"));
    }
    let tree = open_tree(
        CWD,
        root.join(tag),
        OpenTreeFlags::OPEN_TREE_CLONE | OpenTreeFlags::OPEN_TREE_CLOEXEC,
    )?;
    let allowed = libc::MS_RDONLY
        | libc::MS_NOSUID
        | libc::MS_NODEV
        | libc::MS_NOEXEC
        | libc::MS_NOATIME
        | libc::MS_NODIRATIME
        | libc::MS_RELATIME
        | libc::MS_STRICTATIME;
    if flags & !allowed != 0 {
        return Err(io::Error::other("unsupported member bind flags"));
    }
    let mut set = MountAttrFlags::empty();
    for (flag, attribute) in [
        (libc::MS_RDONLY, MountAttrFlags::MOUNT_ATTR_RDONLY),
        (libc::MS_NOSUID, MountAttrFlags::MOUNT_ATTR_NOSUID),
        (libc::MS_NODEV, MountAttrFlags::MOUNT_ATTR_NODEV),
        (libc::MS_NOEXEC, MountAttrFlags::MOUNT_ATTR_NOEXEC),
        (libc::MS_NOATIME, MountAttrFlags::MOUNT_ATTR_NOATIME),
        (libc::MS_STRICTATIME, MountAttrFlags::MOUNT_ATTR_STRICTATIME),
        (libc::MS_NODIRATIME, MountAttrFlags::MOUNT_ATTR_NODIRATIME),
    ] {
        if flags & flag != 0 {
            set |= attribute;
        }
    }
    // Selecting an access-time mode replaces the previous one.
    let clear = if flags & (libc::MS_NOATIME | libc::MS_RELATIME | libc::MS_STRICTATIME) != 0 {
        MountAttrFlags::MOUNT_ATTR__ATIME
    } else {
        MountAttrFlags::empty()
    };
    mount::set_attributes(&tree, set, clear, false, None)?;
    move_mount(
        &tree,
        c"",
        CWD,
        target,
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH | MoveMountFlags::MOVE_MOUNT_T_SYMLINKS,
    )?;
    Ok(())
}

/// The agent owns the policy cgroup directory across the member init's lifetime.
/// Device filters and resource ceilings are applied above the workload leaf.
pub(crate) struct Group {
    root: OwnedFd,
    name: String,
    pub(crate) memory_events: Option<File>,
    oom_kills: u64,
}

impl Group {
    /// Create `member-<id>` under the detached cgroup root, configure resource
    /// ceilings, and open `memory.events` when memory accounting is active.
    pub(crate) fn create(
        cgroups: &OwnedFd,
        id: &str,
        resources: &CgroupResources,
    ) -> io::Result<Self> {
        let root = cgroups.try_clone()?;
        let dir = PathBuf::from(format!("/proc/self/fd/{}", root.as_raw_fd()));
        let memory = cgroup::enable(&dir, resources, true)?;
        let name = format!("member-{id}");
        let path = dir.join(&name);
        fs::create_dir(&path)?;
        let mut group = Self {
            root,
            name,
            memory_events: None,
            oom_kills: 0,
        };
        if memory {
            group.memory_events = Some(File::open(path.join("memory.events"))?);
            group.take_oom()?;
        }
        cgroup::configure(&path, resources)?;
        Ok(group)
    }

    /// Re-read `memory.events` to rearm kernfs `POLLPRI` notifications and
    /// report whether `oom_kill` advanced since the previous read.
    pub(crate) fn take_oom(&mut self) -> io::Result<bool> {
        let Some(events) = self.memory_events.as_mut() else {
            return Ok(false);
        };
        events.rewind()?;
        let mut text = String::new();
        events.read_to_string(&mut text)?;
        let kills: u64 = text
            .lines()
            .find_map(|l| l.strip_prefix("oom_kill "))
            .ok_or_else(|| io::Error::other("missing oom_kill counter"))?
            .parse()
            .map_err(io::Error::other)?;
        let changed = kills > self.oom_kills;
        self.oom_kills = kills;
        Ok(changed)
    }

    pub(crate) fn id(&self) -> &str {
        self.name.strip_prefix("member-").unwrap()
    }

    fn path(&self) -> PathBuf {
        PathBuf::from(format!("/proc/self/fd/{}", self.root.as_raw_fd())).join(&self.name)
    }
}

impl Drop for Group {
    fn drop(&mut self) {
        fn remove(path: &Path) -> io::Result<()> {
            for e in fs::read_dir(path)? {
                let e = e?;
                if e.file_type()?.is_dir() {
                    remove(&e.path())?;
                }
            }
            fs::remove_dir(path)
        }
        let dir = self.path();
        let _ = fs::write(dir.join("cgroup.kill"), "1");
        // cgroup.kill delivers signals before the last task leaves the group.
        let until = std::time::Instant::now() + std::time::Duration::from_secs(2);
        while std::time::Instant::now() < until
            && fs::read_to_string(dir.join("cgroup.events"))
                .is_ok_and(|events| events.lines().any(|line| line == "populated 1"))
        {
            std::thread::sleep(std::time::Duration::from_millis(10));
        }
        if let Err(e) = remove(&dir) {
            eprintln!("gflux-agent: remove member cgroup {}: {e}", self.name);
        }
    }
}

/// Mount the guest cgroup hierarchy and move the calling member process into
/// its pre-created `member-<id>/workload` leaf.
pub(crate) fn join_group(id: &str) -> io::Result<File> {
    cgroup::mount()?;
    let dir = Path::new(cgroup::MOUNT).join(format!("member-{id}"));
    cgroup::join_workload(&dir)
}
