//! Apply OCI limits in the guest before any application task joins the group.
use gflux_abi::boot::CgroupResources;
use std::path::Path;
use std::{fs, io};

fn maximum(limit: i64) -> String {
    if limit == -1 {
        "max".into()
    } else {
        limit.to_string()
    }
}

/// Enable the requested controllers for new children of this directory.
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

/// The parent retains the ceilings even when the workload manages its subtree.
/// A private cgroup namespace exposes only the leaf to runtimes such as HotSpot.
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
