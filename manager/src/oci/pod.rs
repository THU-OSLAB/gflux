//! CRI identities and requested namespace joins.
use super::{config::Config, invalid};
use crate::platform::fs::same_inode;
use serde::{Deserialize, Serialize};
use std::{fs, io, path::Path};

pub(crate) const CONTAINER_TYPE: &str = "io.kubernetes.cri.container-type";
pub(crate) const SANDBOX_ID: &str = "io.kubernetes.cri.sandbox-id";

pub(crate) use gflux_abi::agent::valid_id;

/// One shared Pod namespace path admitted at `create` time and verified against
/// the pinned sandbox supervisor PID in `prepare_resources`.
#[derive(Serialize, Deserialize)]
pub(super) struct PodJoin {
    pub(super) kind: String,
    pub(super) path: String,
}

pub(super) fn is_member(config: &Config) -> bool {
    config
        .annotations
        .get(CONTAINER_TYPE)
        .is_some_and(|kind| kind == "container")
}

/// Return the sandbox a member must join. A sandbox must name itself.
pub(super) fn owner(config: &Config, id: &str) -> io::Result<Option<String>> {
    match config.annotations.get(CONTAINER_TYPE).map(String::as_str) {
        None => Ok(None),
        Some(kind) => {
            let pod = config
                .annotations
                .get(SANDBOX_ID)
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

/// Validate a Pod member's namespace list and return `(clone_mask, shared_joins)`.
pub(super) fn member_namespaces(config: &Config) -> io::Result<(u32, Vec<PodJoin>)> {
    let mut mask = libc::CLONE_NEWNS as u32;
    let mut seen = std::collections::BTreeSet::new();
    let mut joins = Vec::new();
    for ns in &config.linux.namespaces {
        if !seen.insert(ns.kind.as_str()) {
            return Err(invalid(format!("duplicate Pod namespace: {}", ns.kind)));
        }
        let shared = ns.path.is_some();
        let flag = match (ns.kind.as_str(), shared) {
            ("network" | "ipc" | "uts" | "pid", true) => {
                let path = ns.path.as_deref().unwrap();
                if !Path::new(path).is_absolute() {
                    return Err(invalid(format!(
                        "Pod {} namespace path {path:?} must be absolute",
                        ns.kind
                    )));
                }
                joins.push(PodJoin {
                    kind: ns.kind.clone(),
                    path: path.to_owned(),
                });
                0
            }
            ("pid", false) => libc::CLONE_NEWPID,
            ("user", false) => libc::CLONE_NEWUSER,
            ("mount", false) => libc::CLONE_NEWNS,
            ("cgroup", false) => libc::CLONE_NEWCGROUP,
            ("time", false) => libc::CLONE_NEWTIME,
            _ => return Err(invalid(format!("unsupported Pod namespace: {}", ns.kind))),
        };
        mask |= flag as u32;
    }
    if !seen.contains("pid") {
        return Err(invalid(
            "Pod member requires a private or sandbox PID namespace",
        ));
    }
    for kind in ["ipc", "uts", "network"] {
        // The match above accepts these namespaces only as shared joins.
        if !seen.contains(kind) {
            return Err(invalid(format!("member requires the Pod {kind} namespace")));
        }
    }
    Ok((mask, joins))
}

/// Verify each admitted shared namespace path against the pinned sandbox
/// supervisor PID before publishing any member resources.
pub(super) fn check_joins(joins: &[PodJoin], pid: i32) -> io::Result<()> {
    for join in joins {
        let kind = if join.kind == "network" {
            "net"
        } else {
            &join.kind
        };
        let expected = format!("/proc/{pid}/ns/{kind}");
        // The host supervisor represents the guest PID namespace to the shim.
        // Its own host PID namespace inode is shared with unrelated sandboxes.
        if kind == "pid" && join.path != expected {
            return Err(invalid(
                "member PID reference must name its sandbox supervisor",
            ));
        }
        let want = fs::metadata(&expected)?;
        let got = fs::metadata(&join.path)?;
        if !same_inode(&want, &got) {
            return Err(invalid(format!(
                "{kind} namespace does not belong to the requested sandbox"
            )));
        }
    }
    Ok(())
}
