//! Workload launch description and the policy invariants it must satisfy.
//! No host path, host implementation or OCI JSON parser is needed here.
use alloc::string::String;
use alloc::vec::Vec;

pub const FILE_EXPORT: &str = "gflux-file-export";
pub const EXPORT_FILESYSTEM: &str = "gflux-export";
pub const MAGIC: &[u8; 8] = b"GFLXOCI8";
pub const MAX_BYTES: usize = 1024 * 1024;
pub const MAX_STRINGS: usize = 1024;
pub const MAX_MOUNTS: usize = 64;
pub const MAX_STRING_BYTES: usize = 4096;
/// Number of Linux capabilities through CAP_CHECKPOINT_RESTORE, inclusive.
pub const CAP_COUNT: usize = 41;
/// Capability sets in launch wire order.
pub const CAP_SETS: usize = 5;
/// Linux resource IDs run from RLIMIT_CPU through RLIMIT_RTTIME.
pub const MAX_RLIMITS: usize = 16;
pub const ROOT_READONLY: u32 = 1;
pub const TERMINAL: u32 = 2;
pub const NO_NEW_PRIVILEGES: u32 = 4;
pub const WAIT_FOR_START: u32 = 16;
pub const ROOT_OVERLAY: u32 = 1 << 11;
/// A standalone workload must apply its resources.json before exec.
pub const GUEST_LIMITS: u32 = 1 << 12;
pub const MAX_SECCOMP_INSNS: usize = 4096;
pub const MAX_DEVICE_RULES: usize = 256;
pub const HOOKS: u32 = 1 << 18;
const ALL_FLAGS: u32 = HOOKS
    | ROOT_READONLY
    | TERMINAL
    | NO_NEW_PRIVILEGES
    | WAIT_FOR_START
    | ROOT_OVERLAY
    | GUEST_LIMITS;
const NEWNET: u32 = 0x4000_0000;
const MS_REC: u64 = 0x4000;
/// MS_UNBINDABLE, MS_PRIVATE, MS_SLAVE and MS_SHARED.
const PROPAGATIONS: [u64; 4] = [1 << 17, 1 << 18, 1 << 19, 1 << 20];
pub const NEWUSER: u32 = 0x1000_0000;
const NAMESPACES: u32 =
    NEWUSER | 0x80 | 0x0200_0000 | 0x0002_0000 | 0x0400_0000 | 0x0800_0000 | 0x2000_0000 | NEWNET;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Error {
    Version,
    Truncated,
    Bounds,
    String,
    Policy,
    Trailing,
}

impl core::error::Error for Error {}

impl core::fmt::Display for Error {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        f.write_str(match self {
            Self::Version => "unsupported launch version",
            Self::Truncated => "truncated launch description",
            Self::Bounds => "launch bounds exceeded",
            Self::String => "invalid launch string",
            Self::Policy => "inconsistent launch policy",
            Self::Trailing => "trailing launch data",
        })
    }
}

#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct IdMap {
    pub uid: String,
    pub gid: String,
    pub recursive: bool,
}

#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct Mount {
    pub idmap: Option<IdMap>,
    pub target: String,
    pub source: String,
    pub kind: String,
    pub data: String,
    pub flags: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ResourceLimit {
    pub resource: u32,
    pub soft: u64,
    pub hard: u64,
}

#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct Capabilities {
    pub present: u32,
    pub masks: [u64; CAP_SETS],
}

impl Capabilities {
    /// Indices into the presence bitmap and masks, in wire order.
    pub const BOUNDING: usize = 0;
    pub const PERMITTED: usize = 1;
    pub const EFFECTIVE: usize = 2;
    pub const INHERITABLE: usize = 3;
    pub const AMBIENT: usize = 4;
    /// All five sets were specified, even if their masks are empty.
    pub const ALL: u32 = (1 << CAP_SETS) - 1;

    /// Return the requested mask for a set index in 0..CAP_SETS.
    /// An omitted set leaves the existing credentials unchanged.
    pub fn mask(&self, set: usize) -> Option<u64> {
        self.masks
            .get(set)
            .copied()
            .filter(|_| self.present & (1 << set) != 0)
    }

    /// Validate the encoded masks and the relationships between explicit sets.
    pub fn validate(&self) -> Result<(), Error> {
        if self.present & !Self::ALL != 0 {
            return Err(Error::Policy);
        }
        for (set, &mask) in self.masks.iter().enumerate() {
            if mask >> CAP_COUNT != 0 || (mask != 0 && self.mask(set).is_none()) {
                return Err(Error::Policy);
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
                return Err(Error::Policy);
            }
        }
        Ok(())
    }
}

/// Ordered cgroup-device rule. Type and access bits use the Linux BPF device ABI.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct DeviceRule {
    pub allow: bool,
    /// Zero matches both block (1) and character (2) devices.
    pub kind: u32,
    pub major: Option<u32>,
    pub minor: Option<u32>,
    /// Mknod (1), read (2), and write (4).
    pub access: u32,
}

/// Device node created in the workload root after the OCI mounts.
#[derive(Clone, Debug, Eq, PartialEq)]
pub struct DeviceNode {
    pub path: String,
    /// mknod mode: one of `S_IFCHR`, `S_IFBLK` or `S_IFIFO` plus permission bits.
    pub mode: u32,
    pub major: u32,
    pub minor: u32,
    pub uid: u32,
    pub gid: u32,
}

const S_IFMT: u32 = 0o170_000;
const NODE_TYPES: [u32; 3] = [0o020_000, 0o060_000, 0o010_000];

/// Linux sched_setattr parameters. Times are in nanoseconds.
#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct Scheduler {
    pub policy: u32,
    pub flags: u64,
    pub nice: i32,
    pub priority: u32,
    pub runtime: u64,
    pub deadline: u64,
    pub period: u64,
}

#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct Launch {
    pub scheduler: Option<Scheduler>,
    pub io_priority: Option<u32>,
    pub apparmor_profile: Option<String>,
    pub selinux_label: Option<String>,
    pub flags: u32,
    pub namespaces: u32,
    pub uid_map: String,
    pub gid_map: String,
    pub port_start: Option<u16>,
    pub ping_group_range: Option<(u32, u32)>,
    pub devices: Vec<DeviceRule>,
    pub device_nodes: Vec<DeviceNode>,
    /// Little-endian classic BPF sock_filter records.
    pub seccomp: Vec<u64>,
    pub oom_score_adj: Option<i32>,
    pub uid: u32,
    pub gid: u32,
    pub umask: u32,
    /// Terminal columns and rows use the Linux winsize range.
    pub width: u16,
    pub height: u16,
    pub cwd: String,
    pub hostname: String,
    pub argv: Vec<String>,
    pub env: Vec<String>,
    pub groups: Vec<u32>,
    pub mounts: Vec<Mount>,
    pub limits: Vec<ResourceLimit>,
    pub capabilities: Capabilities,
    pub masked_paths: Vec<String>,
    pub readonly_paths: Vec<String>,
    /// mount(2) propagation flags applied to the workload root once it is in
    /// place: zero, or one propagation type optionally with `MS_REC`.
    pub root_propagation: u64,
}

impl Launch {
    /// A terminal with zero columns or rows is distinct from pipe mode.
    pub fn console_size(&self) -> Option<(u16, u16)> {
        (self.flags & TERMINAL != 0).then_some((self.width, self.height))
    }

    /// Check the policy shared by the manager and guest init.
    pub fn validate(&self) -> Result<(), Error> {
        if self
            .oom_score_adj
            .is_some_and(|score| !(-1000..=1000).contains(&score))
            || ((self.port_start.is_some() || self.ping_group_range.is_some())
                && self.namespaces & NEWNET == 0)
            || self.seccomp.len() > MAX_SECCOMP_INSNS
            || self.devices.len() > MAX_DEVICE_RULES
            || self.devices.iter().any(|d| {
                d.kind > 2
                    || !(1..=7).contains(&d.access)
                    || d.major == Some(u32::MAX)
                    || d.minor == Some(u32::MAX)
            })
            || self.device_nodes.len() > MAX_STRINGS
            || self.flags & !ALL_FLAGS != 0
            || self.flags & (ROOT_READONLY | ROOT_OVERLAY) == (ROOT_READONLY | ROOT_OVERLAY)
            || self.namespaces & !NAMESPACES != 0
            || self.umask > 0o777
            || self.argv.is_empty()
            || self.argv[0].is_empty()
            || self.argv.len() > MAX_STRINGS
            || self.env.len() > MAX_STRINGS
            || self.groups.len() > MAX_STRINGS
            || self.mounts.len() > MAX_MOUNTS
            || self.limits.len() > MAX_RLIMITS
            || self.masked_paths.len() > MAX_STRINGS
            || self.readonly_paths.len() > MAX_STRINGS
            || (self.root_propagation != 0
                && !PROPAGATIONS.contains(&(self.root_propagation & !MS_REC)))
        {
            return Err(Error::Bounds);
        }
        // The wire format carries both maps only for a private user namespace.
        let private_user = self.namespaces & NEWUSER != 0;
        let maps = (!self.uid_map.is_empty(), !self.gid_map.is_empty());
        if maps != (private_user, private_user) || !valid_path(&self.cwd) {
            return Err(Error::Policy);
        }
        for entry in &self.env {
            if !entry
                .split_once('=')
                .is_some_and(|(key, _)| !key.is_empty())
            {
                return Err(Error::Policy);
            }
        }
        for mount in &self.mounts {
            if !valid_path(&mount.target)
                || mount
                    .idmap
                    .as_ref()
                    .is_some_and(|map| map.uid.is_empty() || map.gid.is_empty())
            {
                return Err(Error::Policy);
            }
        }
        for path in self.masked_paths.iter().chain(&self.readonly_paths) {
            if !valid_path(path) {
                return Err(Error::Policy);
            }
        }
        for node in &self.device_nodes {
            if !valid_path(&node.path)
                || !NODE_TYPES.contains(&(node.mode & S_IFMT))
                || node.mode & !(S_IFMT | 0o7777) != 0
            {
                return Err(Error::Policy);
            }
        }
        let mut resources = 0u32;
        for limit in &self.limits {
            if limit.resource as usize >= MAX_RLIMITS
                || limit.soft > limit.hard
                || resources & (1 << limit.resource) != 0
            {
                return Err(Error::Policy);
            }
            resources |= 1 << limit.resource;
        }
        self.capabilities.validate()
    }
}

fn valid_path(path: &str) -> bool {
    path.starts_with('/') && !path.split('/').any(|part| part == "..")
}
