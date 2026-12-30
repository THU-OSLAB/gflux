//! Workload launch description and the policy invariants it must satisfy.
//! No host path, host implementation or OCI JSON parser is needed here.
use alloc::string::String;
use alloc::vec::Vec;

/// Mount kind for a single exported host file bind-mounted into the workload.
pub const FILE_EXPORT: &str = "gflux-file-export";
/// Mount kind for an exported host directory tree mounted via `gflux_hostfs`.
pub const EXPORT_FILESYSTEM: &str = "gflux-export";
/// Maximum serialized byte length of a [`Launch`] contract.
pub const MAX_BYTES: usize = 1024 * 1024;
/// Maximum number of entries in `argv`, `env`, `groups`, `device_nodes`, and path lists.
pub const MAX_STRINGS: usize = 1024;
/// Maximum number of mounts in [`Launch::mounts`].
pub const MAX_MOUNTS: usize = 64;
/// Exclusive upper bound in bytes on any single string field inside [`Launch`].
pub const MAX_STRING_BYTES: usize = 4096;
/// Number of Linux capabilities through `CAP_CHECKPOINT_RESTORE`, inclusive.
pub const CAP_COUNT: usize = 41;
/// Capability sets in launch order (`BOUNDING`, `PERMITTED`, `EFFECTIVE`,
/// `INHERITABLE`, `AMBIENT`).
pub const CAP_SETS: usize = 5;
/// Linux resource IDs run from `RLIMIT_CPU` through `RLIMIT_RTTIME`.
pub const MAX_RLIMITS: usize = 16;
/// Maximum classic BPF instructions in [`Launch::seccomp`].
pub const MAX_SECCOMP_INSNS: usize = 4096;
/// Maximum ordered device rules in [`Launch::devices`].
pub const MAX_DEVICE_RULES: usize = 256;

/// Mount the workload root filesystem read-only.
pub const ROOT_READONLY: u32 = 1;
/// Allocate a PTY for the workload console.
pub const TERMINAL: u32 = 2;
/// Set `PR_SET_NO_NEW_PRIVS` before exec.
pub const NO_NEW_PRIVILEGES: u32 = 4;
/// Wait for the manager's start gate before execing the workload.
pub const WAIT_FOR_START: u32 = 16;
/// Mount an ext4 writable upper layer over the read-only hostfs root.
pub const ROOT_OVERLAY: u32 = 1 << 11;
/// A standalone workload must apply its `resources.json` before exec.
pub const GUEST_LIMITS: u32 = 1 << 12;
/// Load and run container-namespace OCI hooks from `container-hooks.json`.
pub const HOOKS: u32 = 1 << 18;
/// Linux `CLONE_NEWUSER` namespace bit.
pub const NEWUSER: u32 = 0x1000_0000;

/// Matches both block and character devices in [`DeviceRule::kind`].
pub const DEVICE_ALL: u32 = 0;
/// Block device type (`BPF_DEVCG_DEV_BLOCK`) in [`DeviceRule::kind`].
pub const DEVICE_BLOCK: u32 = 1;
/// Character device type (`BPF_DEVCG_DEV_CHAR`) in [`DeviceRule::kind`].
pub const DEVICE_CHAR: u32 = 2;
/// Device node creation bit (`BPF_DEVCG_ACC_MKNOD`) in [`DeviceRule::access`].
pub const DEVICE_MKNOD: u32 = 1;
/// Device read bit (`BPF_DEVCG_ACC_READ`) in [`DeviceRule::access`].
pub const DEVICE_READ: u32 = 2;
/// Device write bit (`BPF_DEVCG_ACC_WRITE`) in [`DeviceRule::access`].
pub const DEVICE_WRITE: u32 = 4;
/// All valid device access bits (`DEVICE_MKNOD | DEVICE_READ | DEVICE_WRITE`).
pub const DEVICE_ACCESS_MASK: u32 = DEVICE_MKNOD | DEVICE_READ | DEVICE_WRITE;

const ALL_FLAGS: u32 = HOOKS
    | ROOT_READONLY
    | TERMINAL
    | NO_NEW_PRIVILEGES
    | WAIT_FOR_START
    | ROOT_OVERLAY
    | GUEST_LIMITS;
const NEWNET: u32 = 0x4000_0000;
const MS_REC: u64 = 0x4000;
/// `MS_UNBINDABLE`, `MS_PRIVATE`, `MS_SLAVE`, and `MS_SHARED`.
const PROPAGATIONS: [u64; 4] = [1 << 17, 1 << 18, 1 << 19, 1 << 20];
const NAMESPACES: u32 =
    NEWUSER | 0x80 | 0x0200_0000 | 0x0002_0000 | 0x0400_0000 | 0x0800_0000 | 0x2000_0000 | NEWNET;
const S_IFMT: u32 = 0o170_000;
const NODE_TYPES: [u32; 3] = [0o020_000, 0o060_000, 0o010_000];

/// Validation or serialization error for a [`Launch`] contract.
#[derive(Clone, Debug, Eq, PartialEq)]
pub enum Error {
    /// Serialized launch payload exceeds [`MAX_BYTES`].
    TooLarge { bytes: usize, max: usize },
    /// Malformed or schema-violating JSON payload.
    Format(String),
    /// A policy, range, or string constraint on a launch field failed.
    Invalid(&'static str),
}

impl core::error::Error for Error {}

impl core::fmt::Display for Error {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            Self::TooLarge { bytes, max } => {
                write!(f, "launch payload is {bytes} bytes (max {max})")
            }
            Self::Format(message) => write!(f, "invalid launch JSON: {message}"),
            Self::Invalid(reason) => write!(f, "invalid launch policy: {reason}"),
        }
    }
}

/// UID/GID mapping attached to an idmapped mount.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(deny_unknown_fields))]
pub struct IdMap {
    pub uid: String,
    pub gid: String,
    #[cfg_attr(feature = "serde", serde(default, skip_serializing_if = "is_false"))]
    pub recursive: bool,
}

/// One mount applied inside the workload mount namespace before pivot_root.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(deny_unknown_fields))]
pub struct Mount {
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "Option::is_none")
    )]
    pub idmap: Option<IdMap>,
    pub target: String,
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "String::is_empty")
    )]
    pub source: String,
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "String::is_empty")
    )]
    pub kind: String,
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "String::is_empty")
    )]
    pub data: String,
    #[cfg_attr(feature = "serde", serde(default, skip_serializing_if = "is_zero_u64"))]
    pub flags: u64,
}

/// One POSIX resource limit (`RLIMIT_*`) applied before exec.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(deny_unknown_fields))]
pub struct ResourceLimit {
    pub resource: u32,
    pub soft: u64,
    pub hard: u64,
}

/// Linux capability sets explicitly requested for the workload process.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(default, deny_unknown_fields))]
pub struct Capabilities {
    pub present: u32,
    pub masks: [u64; CAP_SETS],
}

impl Capabilities {
    /// Indices into the presence bitmap and masks.
    pub const BOUNDING: usize = 0;
    pub const PERMITTED: usize = 1;
    pub const EFFECTIVE: usize = 2;
    pub const INHERITABLE: usize = 3;
    pub const AMBIENT: usize = 4;
    /// All five sets were specified, even if their masks are empty.
    pub const ALL: u32 = (1 << CAP_SETS) - 1;

    /// True when no capability sets are specified and all masks are zero.
    pub fn is_empty(&self) -> bool {
        self.present == 0 && self.masks == [0; CAP_SETS]
    }

    /// Return the requested mask for a set index in `0..CAP_SETS`.
    /// An omitted set leaves the existing credentials unchanged.
    pub fn mask(&self, set: usize) -> Option<u64> {
        self.masks
            .get(set)
            .copied()
            .filter(|_| self.present & (1 << set) != 0)
    }

    /// Validate the masks and the subset relationships between explicit sets.
    pub fn validate(&self) -> Result<(), Error> {
        if self.present & !Self::ALL != 0 {
            return Err(Error::Invalid("capabilities.present has unknown bits"));
        }
        for (set, &mask) in self.masks.iter().enumerate() {
            if mask >> CAP_COUNT != 0 {
                return Err(Error::Invalid("capabilities mask exceeds CAP_COUNT"));
            }
            if mask != 0 && self.mask(set).is_none() {
                return Err(Error::Invalid(
                    "capabilities mask is non-zero for an absent set",
                ));
            }
        }
        for (subset, superset) in [
            (Self::EFFECTIVE, Self::PERMITTED),
            (Self::AMBIENT, Self::PERMITTED),
            (Self::AMBIENT, Self::INHERITABLE),
        ] {
            if let (Some(requested), Some(allowed)) = (self.mask(subset), self.mask(superset))
                && requested & !allowed != 0
            {
                return Err(Error::Invalid(
                    "capabilities violate subset invariant (effective/ambient)",
                ));
            }
        }
        Ok(())
    }
}

/// Ordered cgroup-device rule. Type and access bits use the Linux BPF device ABI
/// ([`DEVICE_ALL`], [`DEVICE_BLOCK`], [`DEVICE_CHAR`] and
/// [`DEVICE_MKNOD`], [`DEVICE_READ`], [`DEVICE_WRITE`]).
#[derive(Clone, Debug, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(deny_unknown_fields))]
pub struct DeviceRule {
    pub allow: bool,
    /// [`DEVICE_ALL`] (0), [`DEVICE_BLOCK`] (1), or [`DEVICE_CHAR`] (2).
    pub kind: u32,
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "Option::is_none")
    )]
    pub major: Option<u32>,
    #[cfg_attr(
        feature = "serde",
        serde(default, skip_serializing_if = "Option::is_none")
    )]
    pub minor: Option<u32>,
    /// Bitmask of [`DEVICE_MKNOD`], [`DEVICE_READ`], and [`DEVICE_WRITE`].
    pub access: u32,
}

/// Device node created in the workload root after the OCI mounts.
#[derive(Clone, Debug, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(deny_unknown_fields))]
pub struct DeviceNode {
    pub path: String,
    /// `mknod` mode: one of `S_IFCHR`, `S_IFBLK` or `S_IFIFO` plus permission bits.
    pub mode: u32,
    pub major: u32,
    pub minor: u32,
    pub uid: u32,
    pub gid: u32,
}

/// Linux `sched_setattr` parameters. Times are in nanoseconds.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(default, deny_unknown_fields))]
pub struct Scheduler {
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub policy: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u64"))]
    pub flags: u64,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_i32"))]
    pub nice: i32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub priority: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u64"))]
    pub runtime: u64,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u64"))]
    pub deadline: u64,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u64"))]
    pub period: u64,
}

/// Bounded OCI-derived workload launch contract passed from manager to guest init.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
#[cfg_attr(feature = "serde", serde(default, deny_unknown_fields))]
pub struct Launch {
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub scheduler: Option<Scheduler>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub io_priority: Option<u32>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub apparmor_profile: Option<String>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub selinux_label: Option<String>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub flags: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub namespaces: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "String::is_empty"))]
    pub uid_map: String,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "String::is_empty"))]
    pub gid_map: String,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub port_start: Option<u16>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub ping_group_range: Option<(u32, u32)>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub devices: Vec<DeviceRule>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub device_nodes: Vec<DeviceNode>,
    /// Little-endian classic BPF `sock_filter` records.
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub seccomp: Vec<u64>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Option::is_none"))]
    pub oom_score_adj: Option<i32>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub uid: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub gid: u32,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u32"))]
    pub umask: u32,
    /// Terminal columns in Linux `winsize` range.
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u16"))]
    pub width: u16,
    /// Terminal rows in Linux `winsize` range.
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u16"))]
    pub height: u16,
    pub cwd: String,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "String::is_empty"))]
    pub hostname: String,
    pub argv: Vec<String>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub env: Vec<String>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub groups: Vec<u32>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub mounts: Vec<Mount>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub limits: Vec<ResourceLimit>,
    #[cfg_attr(
        feature = "serde",
        serde(skip_serializing_if = "Capabilities::is_empty")
    )]
    pub capabilities: Capabilities,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub masked_paths: Vec<String>,
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "Vec::is_empty"))]
    pub readonly_paths: Vec<String>,
    /// `mount(2)` propagation flags applied to the workload root once it is in
    /// place: zero, or one propagation type optionally with `MS_REC`.
    #[cfg_attr(feature = "serde", serde(skip_serializing_if = "is_zero_u64"))]
    pub root_propagation: u64,
}

impl Launch {
    /// A terminal with zero columns or rows is distinct from pipe mode.
    pub fn console_size(&self) -> Option<(u16, u16)> {
        (self.flags & TERMINAL != 0).then_some((self.width, self.height))
    }

    /// Check all bounds, string constraints, and policy invariants shared by
    /// the manager and guest init.
    pub fn validate(&self) -> Result<(), Error> {
        if self
            .oom_score_adj
            .is_some_and(|score| !(-1000..=1000).contains(&score))
        {
            return Err(Error::Invalid("oom_score_adj must be in -1000..=1000"));
        }
        if (self.port_start.is_some() || self.ping_group_range.is_some())
            && self.namespaces & NEWNET == 0
        {
            return Err(Error::Invalid(
                "port_start and ping_group_range require a private network namespace",
            ));
        }
        if self.seccomp.len() > MAX_SECCOMP_INSNS {
            return Err(Error::Invalid("seccomp exceeds MAX_SECCOMP_INSNS"));
        }
        if self.devices.len() > MAX_DEVICE_RULES {
            return Err(Error::Invalid("devices exceeds MAX_DEVICE_RULES"));
        }
        if self.devices.iter().any(|d| {
            !matches!(d.kind, DEVICE_ALL | DEVICE_BLOCK | DEVICE_CHAR)
                || d.access == 0
                || d.access & !DEVICE_ACCESS_MASK != 0
                || d.major == Some(u32::MAX)
                || d.minor == Some(u32::MAX)
        }) {
            return Err(Error::Invalid(
                "device rule kind, access, or major/minor is out of range",
            ));
        }
        if self.device_nodes.len() > MAX_STRINGS {
            return Err(Error::Invalid("device_nodes exceeds MAX_STRINGS"));
        }
        if self.flags & !ALL_FLAGS != 0 {
            return Err(Error::Invalid("flags contains unknown bits"));
        }
        if self.flags & (ROOT_READONLY | ROOT_OVERLAY) == (ROOT_READONLY | ROOT_OVERLAY) {
            return Err(Error::Invalid(
                "ROOT_READONLY and ROOT_OVERLAY are mutually exclusive",
            ));
        }
        if self.namespaces & !NAMESPACES != 0 {
            return Err(Error::Invalid("namespaces contains unknown bits"));
        }
        if self.umask > 0o777 {
            return Err(Error::Invalid("umask exceeds 0o777"));
        }
        if self.argv.is_empty() || self.argv[0].is_empty() || self.argv.len() > MAX_STRINGS {
            return Err(Error::Invalid(
                "argv must be non-empty with a non-empty program and at most MAX_STRINGS entries",
            ));
        }
        if self.env.len() > MAX_STRINGS {
            return Err(Error::Invalid("env exceeds MAX_STRINGS"));
        }
        if self.groups.len() > MAX_STRINGS {
            return Err(Error::Invalid("groups exceeds MAX_STRINGS"));
        }
        if self.mounts.len() > MAX_MOUNTS {
            return Err(Error::Invalid("mounts exceeds MAX_MOUNTS"));
        }
        if self.limits.len() > MAX_RLIMITS {
            return Err(Error::Invalid("limits exceeds MAX_RLIMITS"));
        }
        if self.masked_paths.len() > MAX_STRINGS || self.readonly_paths.len() > MAX_STRINGS {
            return Err(Error::Invalid(
                "masked_paths or readonly_paths exceeds MAX_STRINGS",
            ));
        }
        if self.root_propagation != 0 && !PROPAGATIONS.contains(&(self.root_propagation & !MS_REC))
        {
            return Err(Error::Invalid(
                "root_propagation must be 0 or one propagation flag with optional MS_REC",
            ));
        }

        // Both user maps are required iff a private user namespace is requested.
        let private_user = self.namespaces & NEWUSER != 0;
        if (!self.uid_map.is_empty(), !self.gid_map.is_empty()) != (private_user, private_user) {
            return Err(Error::Invalid(
                "uid_map and gid_map are required if and only if NEWUSER is set",
            ));
        }
        if !valid_path(&self.cwd) {
            return Err(Error::Invalid("cwd must be an absolute normalized path"));
        }
        if self.apparmor_profile.is_some() && self.selinux_label.is_some() {
            return Err(Error::Invalid(
                "apparmor_profile and selinux_label are mutually exclusive",
            ));
        }

        for value in [
            self.cwd.as_str(),
            self.hostname.as_str(),
            self.uid_map.as_str(),
            self.gid_map.as_str(),
        ]
        .into_iter()
        .chain(self.apparmor_profile.as_deref())
        .chain(self.selinux_label.as_deref())
        .chain(self.argv.iter().map(String::as_str))
        {
            validate_string(value)?;
        }

        for entry in &self.env {
            validate_string(entry)?;
            if !entry
                .split_once('=')
                .is_some_and(|(key, _)| !key.is_empty())
            {
                return Err(Error::Invalid(
                    "env entry must be KEY=VALUE with a non-empty key",
                ));
            }
        }
        for mount in &self.mounts {
            for value in [&mount.target, &mount.source, &mount.kind, &mount.data] {
                validate_string(value)?;
            }
            if !valid_path(&mount.target) {
                return Err(Error::Invalid(
                    "mount target must be an absolute normalized path",
                ));
            }
            if let Some(map) = &mount.idmap {
                validate_string(&map.uid)?;
                validate_string(&map.gid)?;
                if map.uid.is_empty() || map.gid.is_empty() {
                    return Err(Error::Invalid(
                        "mount idmap requires non-empty uid and gid maps",
                    ));
                }
            }
        }
        for path in self.masked_paths.iter().chain(&self.readonly_paths) {
            validate_string(path)?;
            if !valid_path(path) {
                return Err(Error::Invalid(
                    "masked_paths and readonly_paths entries must be absolute normalized paths",
                ));
            }
        }
        for node in &self.device_nodes {
            validate_string(&node.path)?;
            if !valid_path(&node.path) {
                return Err(Error::Invalid(
                    "device_node path must be an absolute normalized path",
                ));
            }
            if !NODE_TYPES.contains(&(node.mode & S_IFMT)) || node.mode & !(S_IFMT | 0o7777) != 0 {
                return Err(Error::Invalid(
                    "device_node mode must be char, block, or fifo with permission bits only",
                ));
            }
        }
        let mut resources = 0u32;
        for limit in &self.limits {
            if limit.resource as usize >= MAX_RLIMITS {
                return Err(Error::Invalid("rlimit resource is out of range"));
            }
            if limit.soft > limit.hard {
                return Err(Error::Invalid("rlimit soft limit exceeds hard limit"));
            }
            if resources & (1 << limit.resource) != 0 {
                return Err(Error::Invalid("duplicate rlimit resource"));
            }
            resources |= 1 << limit.resource;
        }
        self.capabilities.validate()
    }
}

fn validate_string(value: &str) -> Result<(), Error> {
    if value.len() >= MAX_STRING_BYTES || value.as_bytes().contains(&0) {
        return Err(Error::Invalid(
            "string exceeds MAX_STRING_BYTES or contains a NUL byte",
        ));
    }
    Ok(())
}

fn valid_path(path: &str) -> bool {
    path.starts_with('/') && !path.split('/').any(|part| part == "..")
}

#[cfg(feature = "serde")]
fn is_false(value: &bool) -> bool {
    !*value
}

#[cfg(feature = "serde")]
fn is_zero_u16(value: &u16) -> bool {
    *value == 0
}

#[cfg(feature = "serde")]
fn is_zero_u32(value: &u32) -> bool {
    *value == 0
}

#[cfg(feature = "serde")]
fn is_zero_i32(value: &i32) -> bool {
    *value == 0
}

#[cfg(feature = "serde")]
fn is_zero_u64(value: &u64) -> bool {
    *value == 0
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    #[test]
    fn rejects_simultaneous_apparmor_and_selinux() {
        let mut launch = Launch {
            cwd: "/".into(),
            argv: vec!["/bin/true".into()],
            apparmor_profile: Some("confined".into()),
            ..Launch::default()
        };
        assert_eq!(launch.validate(), Ok(()));
        launch.selinux_label = Some("system_u:system_r:container_t:s0".into());
        assert!(matches!(launch.validate(), Err(Error::Invalid(_))));
        launch.apparmor_profile = None;
        assert_eq!(launch.validate(), Ok(()));
    }
}
