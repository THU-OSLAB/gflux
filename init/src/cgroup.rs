//! Guest cgroup v2 mounts, controller delegation, workload placement, and OCI limits.
use crate::{mount, syscall};
use gflux_abi::boot::CgroupResources;
use rustix::mount::{FsMountFlags, FsOpenFlags, MountAttrFlags, fsconfig_create, fsmount, fsopen};
use std::fs::{self, File};
use std::io;
use std::os::fd::OwnedFd;
use std::path::Path;

/// Mountpoint for the private guest cgroup v2 hierarchy used by init and members.
pub(crate) const MOUNT: &str = "/gflux-cgroup";

/// Mount the guest cgroup v2 hierarchy at [`MOUNT`].
pub(crate) fn mount() -> io::Result<()> {
    mount::mkdir(MOUNT, 0o700)?;
    let target = syscall::string(MOUNT)?;
    mount::mount(
        Some(c"none"),
        &target,
        Some(c"cgroup2"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )
}

/// Open a detached cgroup v2 superblock mount so the exec agent can traverse
/// member and workload cgroups without exposing a global mountpoint.
pub(crate) fn mount_detached() -> io::Result<OwnedFd> {
    let context = fsopen("cgroup2", FsOpenFlags::FSOPEN_CLOEXEC)?;
    fsconfig_create(&context)?;
    Ok(fsmount(
        &context,
        FsMountFlags::FSMOUNT_CLOEXEC,
        MountAttrFlags::MOUNT_ATTR_NOSUID
            | MountAttrFlags::MOUNT_ATTR_NODEV
            | MountAttrFlags::MOUNT_ATTR_NOEXEC,
    )?)
}

/// Open `directory` (pinning the policy ancestor across `CLONE_NEWCGROUP`) and
/// move the calling process into its `workload` leaf.
pub(crate) fn join_workload(directory: &Path) -> io::Result<File> {
    let policy = File::open(directory)?;
    fs::write(directory.join("workload/cgroup.procs"), b"0")?;
    Ok(policy)
}

fn maximum(limit: i64) -> String {
    if limit == -1 {
        "max".into()
    } else {
        limit.to_string()
    }
}

/// Enable the requested controllers in `dir/cgroup.subtree_control` for new
/// children. Returns `true` when the `memory` controller was enabled.
pub(crate) fn enable(dir: &Path, r: &CgroupResources, monitor_oom: bool) -> io::Result<bool> {
    let cpu = r.cpu_weight.is_some() || r.cpu_quota.is_some() || r.cpu_period.is_some();
    // Even an unlimited Pod member can lose a process to an ancestor's OOM.
    let memory = r.memory_limit.is_some()
        || r.memory_min.is_some()
        || r.memory_low.is_some()
        || r.memory_high.is_some()
        || r.oom_group.is_some()
        || (monitor_oom
            && fs::read_to_string(dir.join("cgroup.controllers"))?
                .split_whitespace()
                .any(|name| name == "memory"));
    for (needed, controller) in [
        (cpu, "+cpu"),
        (!r.hugepages.is_empty(), "+hugetlb"),
        (!r.io_max.is_empty() || !r.io_weight.is_empty(), "+io"),
        (memory, "+memory"),
        (r.pids_limit.is_some(), "+pids"),
        (r.cpus.is_some() || r.mems.is_some(), "+cpuset"),
    ] {
        if needed {
            fs::write(dir.join("cgroup.subtree_control"), controller)?;
        }
    }
    Ok(memory)
}

/// Create `parent/workload` and apply OCI limits to both `parent` and the leaf.
///
/// Keeping ceilings on `parent` prevents a workload that delegates its own
/// subtree from escaping them; a private cgroup namespace roots the workload at
/// `leaf` so runtimes such as HotSpot observe the exact limits directly.
pub(crate) fn configure(parent: &Path, r: &CgroupResources) -> io::Result<()> {
    let leaf = parent.join("workload");
    enable(parent, r, false)?;
    fs::create_dir(&leaf)?;
    for path in [parent, leaf.as_path()] {
        for (size, bytes) in &r.hugepages {
            let limit = bytes.to_string();
            fs::write(path.join(format!("hugetlb.{size}.max")), &limit)?;
            let reserved = path.join(format!("hugetlb.{size}.rsvd.max"));
            if reserved.try_exists()? {
                fs::write(reserved, &limit)?;
            }
        }
        for (file, entries) in [("io.max", &r.io_max), ("io.weight", &r.io_weight)] {
            for value in entries {
                fs::write(path.join(file), value)?;
            }
        }
        if let Some(weight) = r.cpu_weight {
            fs::write(path.join("cpu.weight"), weight.to_string())?;
        }
        if r.cpu_quota.is_some() || r.cpu_period.is_some() {
            let quota = maximum(r.cpu_quota.unwrap_or(-1));
            fs::write(
                path.join("cpu.max"),
                format!("{quota} {}", r.cpu_period.unwrap_or(100000)),
            )?;
        }
        for (file, value) in [("cpuset.mems", &r.mems), ("cpuset.cpus", &r.cpus)] {
            if let Some(list) = value {
                fs::write(path.join(file), list)?;
            }
        }
        for (file, limit) in [
            ("memory.max", r.memory_limit),
            ("memory.min", r.memory_min),
            ("memory.low", r.memory_low),
            ("memory.high", r.memory_high),
            ("pids.max", r.pids_limit),
        ] {
            if let Some(limit) = limit {
                fs::write(path.join(file), maximum(limit))?;
            }
        }
        if let Some(group) = r.oom_group {
            fs::write(path.join("memory.oom.group"), if group { "1" } else { "0" })?;
        }
    }
    Ok(())
}
