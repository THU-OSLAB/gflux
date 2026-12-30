//! Host boot inputs, distinct from the workload's OCI-derived launch data.
use alloc::{string::String, vec::Vec};

/// One export the host process hands to the guest: an inherited descriptor
/// for the root of a detached host mount tree, registered under `tag`.
/// The bootstrap mounts the export at `target` when it has one; init mounts
/// the others by tag. Each export can be mounted once.
#[derive(Clone, Debug, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HostExport {
    pub tag: String,
    pub fd: i32,
    #[serde(default)]
    pub target: Option<String>,
    #[serde(default)]
    pub readonly: bool,
    /// The host or another sandbox may change the export while the guest
    /// runs; the guest then expires its cached names and attributes.
    #[serde(default)]
    pub shared: bool,
}

/// Version of the manager-to-init attachments.json contract.
pub const ATTACHMENTS_VERSION: u32 = 1;
/// Only ext4 upper layers are supported by guest init.
pub const UPPER_FSTYPE: &str = "ext4";

/// An ID names a registered block device in the guest. The backing path
/// stays with the manager.
#[derive(Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Attachment {
    pub id: u32,
    pub role: String,
    pub target: String,
    pub kind: String,
    pub fstype: String,
    pub readonly: bool,
}

/// The overlay launch carries exactly one writable upper attachment.
#[derive(serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct AttachmentDocument {
    pub version: u32,
    pub attachments: Vec<Attachment>,
}

/// A permanent neighbor from the OCI network namespace's ARP table.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct NetArp {
    /// Neighbor IPv4 address.
    pub ip: String,
    /// Neighbor hardware address, `aa:bb:cc:dd:ee:ff`.
    pub mac: String,
}

/// Network configuration copied from the container's OCI network namespace.
///
/// The manager publishes it to the guest at OCI start, after the caller has
/// configured the namespace; init applies it to the guest netdev before the
/// workload runs. The namespace keeps only the transport interface that
/// carries the frames.
#[derive(Clone, Debug, Default, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LinuxNet {
    /// Interface in the OCI namespace that init binds to the guest netdev.
    pub ifname: String,
    /// Hardware address of that interface.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mac: Option<String>,
    /// Interface MTU.
    #[serde(default)]
    pub mtu: u32,
    /// IPv4 addresses in `ADDRESS/PREFIX` form.
    #[serde(default)]
    pub addresses: Vec<String>,
    /// Default IPv4 gateway; the interface may have no default route.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub gateway: Option<String>,
    /// Permanent neighbor entries to install on the guest netdev.
    #[serde(default)]
    pub arp: Vec<NetArp>,
}

/// Guest cgroup v2 settings applied before the workload starts.
/// Limits use -1 for unlimited. CPU and NUMA lists use guest IDs.
#[derive(Default, Debug, PartialEq, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct CgroupResources {
    pub cpu_weight: Option<u32>,
    pub cpu_period: Option<u64>,
    pub cpu_quota: Option<i64>,
    pub cpus: Option<String>,
    pub mems: Option<String>,
    pub memory_limit: Option<i64>,
    pub memory_min: Option<i64>,
    pub memory_low: Option<i64>,
    pub memory_high: Option<i64>,
    pub pids_limit: Option<i64>,
    pub oom_group: Option<bool>,
    #[serde(
        default,
        skip_serializing_if = "alloc::collections::BTreeMap::is_empty"
    )]
    pub hugepages: alloc::collections::BTreeMap<String, u64>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub io_max: Vec<String>,
    #[serde(default, skip_serializing_if = "Vec::is_empty")]
    pub io_weight: Vec<String>,
}

#[derive(Clone, Debug, serde::Serialize, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct LinuxBoot {
    pub version: u32,
    pub kernel: String,
    pub interpreter: String,
    pub program: String,
    pub arguments: Vec<String>,
    pub environment: Vec<String>,
    pub cpus: Vec<u32>,
    pub memory_bytes: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub oom_score_adj: Option<i32>,
    #[serde(default)]
    pub counter_hz: u64,
    #[serde(default)]
    pub command_line: String,
    /// Authorize the packet backend in the network namespace chosen at launch.
    #[serde(default)]
    pub packet_network: bool,
    #[serde(default)]
    pub diagnostics: Option<String>,
    #[serde(default)]
    pub exports: Vec<HostExport>,
}
