//! Resources of one OCI member inside its Pod guest.
use crate::{mount, syscall};
use gflux_abi::boot::MemberResources;
use rustix::fs::CWD;
use rustix::mount::{MoveMountFlags, OpenTreeFlags, move_mount, open_tree};
use std::ffi::CStr;
use std::fs::{self, File};
use std::io::{self, Read, Seek};
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::{Path, PathBuf};

pub(crate) fn exports(id: &str) -> io::Result<PathBuf> {
    if !gflux_abi::linux::agent::valid_id(id) {
        return Err(io::Error::other("invalid member ID"));
    }
    Ok(Path::new("/gflux-pod/members").join(id))
}

/// Clone an admitted subtree in the guest, set VFS flags before publishing it,
/// and attach it at the already resolved mountpoint.
pub(crate) fn bind(root: &Path, tag: &str, target: &CStr, flags: u64) -> io::Result<()> {
    if !gflux_abi::linux::agent::valid_id(tag) {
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
    let mut attr = mount::MountAttr {
        set: flags & (libc::MS_RDONLY | libc::MS_NOSUID | libc::MS_NODEV | libc::MS_NOEXEC),
        ..Default::default()
    };
    if flags & (libc::MS_NOATIME | libc::MS_RELATIME | libc::MS_STRICTATIME) != 0 {
        attr.clear = 0x70; // MOUNT_ATTR__ATIME
        if flags & libc::MS_NOATIME != 0 {
            attr.set |= 0x10;
        } else if flags & libc::MS_STRICTATIME != 0 {
            attr.set |= 0x20;
        }
    }
    if flags & libc::MS_NODIRATIME != 0 {
        attr.set |= 0x80;
    }
    // SAFETY: tree is owned and attr is the Linux mount_attr layout.
    syscall::check(
        unsafe {
            libc::syscall(
                libc::SYS_mount_setattr,
                tree.as_raw_fd(),
                c"".as_ptr(),
                libc::AT_EMPTY_PATH,
                &attr,
                std::mem::size_of_val(&attr),
            )
        },
        "set member mount attributes",
    )?;
    move_mount(
        &tree,
        c"",
        CWD,
        target,
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH | MoveMountFlags::MOVE_MOUNT_T_SYMLINKS,
    )?;
    Ok(())
}

/// The agent owns the policy directory across the member init's lifetime.
/// Device filters and resource ceilings are applied above the workload leaf.
pub(crate) struct Group {
    root: OwnedFd,
    name: String,
    pub(crate) memory_events: Option<File>,
    oom_kills: u64,
}
impl Group {
    pub(crate) fn create(
        cgroups: &OwnedFd,
        id: &str,
        resources: &MemberResources,
    ) -> io::Result<Self> {
        let root = cgroups.try_clone()?;
        let dir = PathBuf::from(format!("/proc/self/fd/{}", root.as_raw_fd()));
        let cpu = resources.cpu_weight.is_some()
            || resources.cpu_quota.is_some()
            || resources.cpu_period.is_some();
        // An unlimited member can also lose a process to an ancestor's OOM.
        let mem = resources.oom_group.is_some()
            || resources.memory_limit.is_some()
            || fs::read_to_string(dir.join("cgroup.controllers"))?
                .split_whitespace()
                .any(|name| name == "memory");
        for (enable, controller) in [(cpu, "+cpu"), (mem, "+memory")] {
            if enable {
                fs::write(dir.join("cgroup.subtree_control"), controller)?;
            }
        }
        let name = format!("member-{id}");
        let path = dir.join(&name);
        fs::create_dir(&path)?;
        let mut group = Self {
            root,
            name,
            memory_events: None,
            oom_kills: 0,
        };
        if mem {
            group.memory_events = Some(File::open(path.join("memory.events"))?);
            group.take_oom()?;
        }
        if let Some(weight) = resources.cpu_weight {
            fs::write(path.join("cpu.weight"), weight.to_string())?;
        }
        if resources.cpu_quota.is_some() || resources.cpu_period.is_some() {
            let quota = resources
                .cpu_quota
                .filter(|q| *q > 0)
                .map_or("max".to_owned(), |n| n.to_string());
            fs::write(
                path.join("cpu.max"),
                format!("{quota} {}", resources.cpu_period.unwrap_or(100000)),
            )?;
        }
        if let Some(limit) = resources.memory_limit {
            fs::write(
                path.join("memory.max"),
                if limit < 0 {
                    "max".into()
                } else {
                    limit.to_string()
                },
            )?;
        }
        if let Some(group) = resources.oom_group {
            fs::write(path.join("memory.oom.group"), if group { "1" } else { "0" })?;
        }
        fs::create_dir(path.join("workload"))?;
        Ok(group)
    }
    /// Reading the hierarchical counter also rearms kernfs poll notifications.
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

pub(crate) fn join_group(id: &str) -> io::Result<File> {
    mount::mkdir("/gflux-cgroup", 0o700)?;
    mount::mount(
        Some(c"none"),
        c"/gflux-cgroup",
        Some(c"cgroup2"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )?;
    let dir = Path::new("/gflux-cgroup").join(format!("member-{id}"));
    let policy = File::open(&dir)?;
    fs::write(dir.join("workload/cgroup.procs"), "0")?;
    Ok(policy)
}
