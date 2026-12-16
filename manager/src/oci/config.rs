//! OCI runtime config schema and bounded config.json loading.
use serde::Deserialize;
use std::collections::BTreeMap;
use std::fs::File;
use std::io::{self, Read};
use std::path::{Path, PathBuf};

use super::capabilities::Capabilities;
use super::devices::{DeviceNode, DevicePolicy};
use super::limits::ResourceLimit;
use super::mounts::Mount;

const CONFIG_LIMIT: u64 = 1024 * 1024;

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct Config {
    pub(super) hooks: Option<super::hooks::Hooks>,
    pub(super) oci_version: String,
    pub(super) root: Root,
    pub(super) process: Process,
    #[serde(default)]
    pub(super) mounts: Vec<Mount>,
    #[serde(default)]
    pub(super) hostname: String,
    #[serde(default)]
    pub(super) annotations: BTreeMap<String, String>,
    #[serde(default)]
    pub(super) linux: Linux,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Root {
    pub(super) path: PathBuf,
    #[serde(default)]
    pub(super) readonly: bool,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct Process {
    pub(super) args: Vec<String>,
    #[serde(default)]
    pub(super) env: Vec<String>,
    pub(super) cwd: String,
    pub(super) user: User,
    #[serde(default)]
    pub(super) terminal: bool,
    #[serde(default)]
    pub(super) no_new_privileges: bool,
    pub(super) oom_score_adj: Option<i32>,
    pub(super) scheduler: Option<super::scheduling::Schedule>,
    pub(super) io_priority: Option<super::scheduling::IoPriority>,
    pub(super) apparmor_profile: Option<String>,
    pub(super) selinux_label: Option<String>,
    pub(super) console_size: Option<ConsoleSize>,
    #[serde(default)]
    pub(super) rlimits: Vec<ResourceLimit>,
    pub(super) capabilities: Option<Capabilities>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct User {
    pub(super) uid: u32,
    pub(super) gid: u32,
    #[serde(default)]
    pub(super) additional_gids: Vec<u32>,
    pub(super) umask: Option<u32>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct ConsoleSize {
    pub(super) width: u16,
    pub(super) height: u16,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct Linux {
    #[serde(default, rename = "uidMappings")]
    pub(super) uid_mappings: Vec<super::idmap::Range>,
    #[serde(default, rename = "gidMappings")]
    pub(super) gid_mappings: Vec<super::idmap::Range>,
    pub(super) seccomp: Option<crate::seccomp::Policy>,
    pub(super) cgroups_path: Option<PathBuf>,
    #[serde(default)]
    pub(super) devices: Vec<DeviceNode>,
    #[serde(default)]
    pub(super) resources: Resources,
    #[serde(default)]
    pub(super) sysctl: BTreeMap<String, String>,
    #[serde(default)]
    pub(super) namespaces: Vec<Namespace>,
    #[serde(default)]
    pub(super) masked_paths: Vec<String>,
    #[serde(default)]
    pub(super) readonly_paths: Vec<String>,
    pub(super) rootfs_propagation: Option<String>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct Resources {
    #[serde(default)]
    pub(super) cpu: Cpu,
    #[serde(default)]
    pub(super) memory: Memory,
    #[serde(default)]
    pub(super) pids: Limit,
    #[serde(default)]
    pub(super) unified: BTreeMap<String, String>,
    #[serde(default)]
    pub(super) devices: Vec<DevicePolicy>,
    #[serde(rename = "blockIO")]
    pub(super) block_io: Option<super::storage::BlockIo>,
    #[serde(default)]
    pub(super) hugepage_limits: Vec<super::storage::HugePage>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Cpu {
    #[serde(default)]
    pub(super) shares: u64,
    pub(super) period: Option<u64>,
    pub(super) quota: Option<i64>,
    pub(super) cpus: Option<String>,
    pub(super) mems: Option<String>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Memory {
    pub(super) limit: Option<i64>,
    pub(super) reservation: Option<i64>,
}

#[derive(Default, Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Limit {
    pub(super) limit: Option<i64>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Namespace {
    #[serde(rename = "type")]
    pub(super) kind: String,
    pub(super) path: Option<String>,
}

pub(super) fn read(path: &Path) -> io::Result<Vec<u8>> {
    let mut json = Vec::new();
    File::open(path)?
        .take(CONFIG_LIMIT + 1)
        .read_to_end(&mut json)?;
    if json.len() as u64 > CONFIG_LIMIT {
        return Err(super::invalid("OCI document exceeds 1 MiB"));
    }
    Ok(json)
}

impl Process {
    /// Read the process description named by `runtime exec --process`.
    pub(super) fn load(path: &Path) -> io::Result<Self> {
        serde_json::from_slice(&read(path)?)
            .map_err(|e| super::invalid(format!("OCI process: {e}")))
    }
}

impl Config {
    pub(super) fn parse(bytes: &[u8]) -> io::Result<Self> {
        let config: Self =
            serde_json::from_slice(bytes).map_err(|e| super::invalid(format!("OCI JSON: {e}")))?;
        let version: Vec<_> = config.oci_version.split('.').collect();
        if version.len() != 3
            || version[0] != "1"
            || version[1].parse::<u32>().is_err()
            || version[2].parse::<u32>().is_err()
        {
            return Err(super::invalid("expected an OCI 1.x.y version"));
        }
        Ok(config)
    }
}
