//! CRI identities, requested namespace joins and member cgroup policy.
use super::{
    config::{Config, Resources},
    invalid, limits,
};
use gflux_abi::boot::MemberResources;
use std::os::unix::fs::MetadataExt;
use std::{fs, io, path::Path};

const KIND: &str = "io.kubernetes.cri.container-type";
const SANDBOX: &str = "io.kubernetes.cri.sandbox-id";

pub(crate) use gflux_abi::linux::agent::valid_id;

pub(super) fn is_member(config: &Config) -> bool {
    config
        .annotations
        .get(KIND)
        .is_some_and(|kind| kind == "container")
}

/// Return the sandbox a member must join. A sandbox must name itself.
pub(crate) fn owner(bundle: &Path, id: &str) -> io::Result<Option<String>> {
    let config = Config::load(bundle)?;
    match config.annotations.get(KIND).map(String::as_str) {
        None => Ok(None),
        Some(kind) => {
            let pod = config
                .annotations
                .get(SANDBOX)
                .filter(|p| valid_id(p))
                .ok_or_else(|| invalid("invalid CRI sandbox ID"))?;
            match kind {
                "sandbox" if pod == id => Ok(None),
                "container" if pod != id => Ok(Some(pod.clone())),
                _ => Err(invalid("invalid CRI container type or sandbox identity")),
            }
        }
    }
}

pub(super) fn member_namespaces(config: &Config) -> io::Result<u32> {
    let mut mask = libc::CLONE_NEWNS as u32;
    let mut seen = std::collections::BTreeSet::new();
    for ns in &config.linux.namespaces {
        if !seen.insert(&ns.kind) {
            return Err(invalid("duplicate namespace entry"));
        }
        let shared = ns.path.is_some();
        let flag = match (ns.kind.as_str(), shared) {
            ("network" | "ipc" | "uts" | "pid", true) => 0,
            ("pid", false) => libc::CLONE_NEWPID,
            ("mount", false) => libc::CLONE_NEWNS,
            ("cgroup", false) => libc::CLONE_NEWCGROUP,
            ("time", false) => libc::CLONE_NEWTIME,
            _ => return Err(invalid(format!("unsupported Pod namespace: {}", ns.kind))),
        };
        mask |= flag as u32;
    }
    if !config.linux.namespaces.iter().any(|ns| ns.kind == "pid") {
        return Err(invalid(
            "Pod member requires a private or sandbox PID namespace",
        ));
    }
    for kind in ["ipc", "uts", "network"] {
        if !config
            .linux
            .namespaces
            .iter()
            .any(|ns| ns.kind == kind && ns.path.is_some())
        {
            return Err(invalid(format!("member requires the Pod {kind} namespace")));
        }
    }
    Ok(mask)
}

/// Check the OCI references against the pinned sandbox supervisor before
/// publishing any member resources. Namespace paths alone do not select a Pod.
pub(super) fn check_joins(config: &Config, sandbox: &str, pid: i32) -> io::Result<()> {
    if config.annotations.get(SANDBOX).map(String::as_str) != Some(sandbox) {
        return Err(invalid("CRI member sandbox identity changed"));
    }
    for ns in &config.linux.namespaces {
        if let Some(path) = &ns.path {
            if !Path::new(path).is_absolute()
                || !matches!(ns.kind.as_str(), "ipc" | "uts" | "network" | "pid")
            {
                return Err(invalid("invalid Pod namespace reference"));
            }
            let kind = if ns.kind == "network" {
                "net"
            } else {
                &ns.kind
            };
            let expected = format!("/proc/{pid}/ns/{kind}");
            // The host supervisor represents the guest PID namespace to the shim.
            // Its own host PID namespace inode is shared with unrelated sandboxes.
            if kind == "pid" && path != &expected {
                return Err(invalid(
                    "member PID reference must name its sandbox supervisor",
                ));
            }
            let want = fs::metadata(expected)?;
            let got = fs::metadata(path)?;
            if (want.dev(), want.ino()) != (got.dev(), got.ino()) {
                return Err(invalid(format!(
                    "{kind} namespace does not belong to the requested sandbox"
                )));
            }
        }
    }
    Ok(())
}

pub(super) fn resources(r: &Resources) -> io::Result<MemberResources> {
    let cpu_period = r.cpu.period.filter(|n| *n != 0);
    let cpu_quota = r.cpu.quota.filter(|n| *n != 0);
    if cpu_period.is_some_and(|n| !(1000..=1000000).contains(&n))
        || cpu_quota.is_some_and(|n| n != -1 && n < 1000)
        || r.memory.limit.is_some_and(|n| n < -1)
    {
        return Err(invalid("invalid Pod member CPU or memory limit"));
    }
    let mut oom_group = None;
    for (key, value) in &r.unified {
        oom_group = match (key.as_str(), value.as_str()) {
            ("memory.oom.group", "0") => Some(false),
            ("memory.oom.group", "1") => Some(true),
            _ => {
                return Err(invalid(format!(
                    "unsupported member cgroup policy {key}={value}"
                )));
            }
        };
    }
    Ok(MemberResources {
        cpu_weight: limits::cpu_weight(r.cpu.shares)?,
        cpu_period,
        cpu_quota,
        memory_limit: r.memory.limit,
        oom_group,
    })
}
