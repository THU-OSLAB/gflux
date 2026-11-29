//! Bounded workload launch format. No host paths, backend implementation or OCI
//! JSON parser is required by the consumer. Version 6 matches the existing init.
use alloc::string::{String, ToString};
use alloc::vec::Vec;

pub const FILE_EXPORT: &str = "gflux-file-export";
pub const EXPORT_FILESYSTEM: &str = "gflux-export";
pub const IMMUTABLE_ROOT_REQUEST: u64 = 0x4746_0001;

pub const MAGIC: &[u8; 8] = b"GFLXOCI6";
pub const MAX_BYTES: usize = 1024 * 1024;
pub const MAX_STRINGS: usize = 1024;
pub const MAX_MOUNTS: usize = 64;
pub const MAX_STRING_BYTES: usize = 4096;
pub const CAP_SETS: usize = 5;
pub const ROOT_READONLY: u32 = 1;
pub const TERMINAL: u32 = 2;
pub const NO_NEW_PRIVILEGES: u32 = 4;
pub const IMMUTABLE_EXEC: u32 = 8;
pub const WAIT_FOR_START: u32 = 16;
const WIRE_OOM_SCORE_ADJ: u32 = 32;
const WIRE_PORT_START: u32 = 64;
const WIRE_PING_GROUP_RANGE: u32 = 128;
const WIRE_SECCOMP: u32 = 512;
pub const MAX_SECCOMP_INSNS: usize = 4096;
const WIRE_DEVICES: u32 = 256;
pub const MAX_DEVICE_RULES: usize = 256;
const ALL_FLAGS: u32 =
    ROOT_READONLY | TERMINAL | NO_NEW_PRIVILEGES | IMMUTABLE_EXEC | WAIT_FOR_START;
const NEWNET: u32 = 0x4000_0000;
const NAMESPACES: u32 =
    0x80 | 0x0200_0000 | 0x0002_0000 | 0x0400_0000 | 0x0800_0000 | 0x2000_0000 | 0x4000_0000;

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
pub struct Mount {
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
    pub fn validate(&self) -> Result<(), Error> {
        if self.present & !0x1f != 0 || self.masks.iter().any(|mask| mask >> 41 != 0) {
            return Err(Error::Policy);
        }
        for index in 0..CAP_SETS {
            if self.present & (1 << index) == 0 && self.masks[index] != 0 {
                return Err(Error::Policy);
            }
        }
        for (subset, superset) in [(2, 1), (4, 1), (4, 3)] {
            let both = (1 << subset) | (1 << superset);
            if self.present & both == both && self.masks[subset] & !self.masks[superset] != 0 {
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

#[derive(Clone, Debug, Default, Eq, PartialEq)]
pub struct Launch {
    pub flags: u32,
    pub namespaces: u32,
    pub port_start: Option<u16>,
    pub ping_group_range: Option<(u32, u32)>,
    pub devices: Vec<DeviceRule>,
    /// Little-endian classic BPF sock_filter records.
    pub seccomp: Vec<u64>,
    pub oom_score_adj: Option<i32>,
    pub uid: u32,
    pub gid: u32,
    pub umask: u32,
    pub width: u32,
    pub height: u32,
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
}

impl Launch {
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
            || self.flags & !ALL_FLAGS != 0
            || self.namespaces & !NAMESPACES != 0
            || self.umask > 0o777
            || self.argv.is_empty()
            || self.argv[0].is_empty()
            || self.argv.len() > MAX_STRINGS
            || self.env.len() > MAX_STRINGS
            || self.groups.len() > MAX_STRINGS
            || self.mounts.len() > MAX_MOUNTS
            || self.limits.len() > 16
            || self.masked_paths.len() > MAX_STRINGS
            || self.readonly_paths.len() > MAX_STRINGS
        {
            return Err(Error::Bounds);
        }
        if self.flags & IMMUTABLE_EXEC != 0 && self.flags & ROOT_READONLY == 0 {
            return Err(Error::Policy);
        }
        if !self.cwd.starts_with('/') {
            return Err(Error::Policy);
        }
        for value in self
            .argv
            .iter()
            .chain(&self.env)
            .chain([&self.cwd, &self.hostname])
        {
            check_string(value)?;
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
            if !valid_path(&mount.target) {
                return Err(Error::Policy);
            }
            for value in [&mount.target, &mount.source, &mount.kind, &mount.data] {
                check_string(value)?;
            }
        }
        for path in self.masked_paths.iter().chain(&self.readonly_paths) {
            if !valid_path(path) {
                return Err(Error::Policy);
            }
            check_string(path)?;
        }
        let mut resources = 0u32;
        for limit in &self.limits {
            if limit.resource >= 16
                || limit.soft > limit.hard
                || resources & (1 << limit.resource) != 0
            {
                return Err(Error::Policy);
            }
            resources |= 1 << limit.resource;
        }
        self.capabilities.validate()
    }

    pub fn encode(&self) -> Result<Vec<u8>, Error> {
        self.validate()?;
        let mut writer = Writer(MAGIC.to_vec());
        let mut wire_flags = self.flags;
        if !self.seccomp.is_empty() {
            wire_flags |= WIRE_SECCOMP;
        }
        if !self.devices.is_empty() {
            wire_flags |= WIRE_DEVICES;
        }
        if self.oom_score_adj.is_some() {
            wire_flags |= WIRE_OOM_SCORE_ADJ;
        }
        if self.port_start.is_some() {
            wire_flags |= WIRE_PORT_START;
        }
        if self.ping_group_range.is_some() {
            wire_flags |= WIRE_PING_GROUP_RANGE;
        }
        for word in [
            wire_flags,
            self.namespaces,
            self.uid,
            self.gid,
            self.umask,
            self.width,
            self.height,
            self.argv.len() as u32,
            self.env.len() as u32,
            self.groups.len() as u32,
            self.mounts.len() as u32,
            self.limits.len() as u32,
        ] {
            writer.word(word);
        }
        writer.string(&self.cwd)?;
        writer.string(&self.hostname)?;
        for value in self.argv.iter().chain(&self.env) {
            writer.string(value)?;
        }
        for group in &self.groups {
            writer.word(*group);
        }
        for mount in &self.mounts {
            writer.wide(mount.flags);
            for value in [&mount.target, &mount.source, &mount.kind, &mount.data] {
                writer.string(value)?;
            }
        }
        for limit in &self.limits {
            writer.word(limit.resource);
            writer.wide(limit.soft);
            writer.wide(limit.hard);
        }
        writer.word(self.capabilities.present);
        for mask in self.capabilities.masks {
            writer.wide(mask);
        }
        writer.word(self.masked_paths.len() as u32);
        writer.word(self.readonly_paths.len() as u32);
        for path in self.masked_paths.iter().chain(&self.readonly_paths) {
            writer.string(path)?;
        }
        if let Some(score) = self.oom_score_adj {
            writer.word(score as u32);
        }
        if let Some(port) = self.port_start {
            writer.word(u32::from(port));
        }
        if let Some((low, high)) = self.ping_group_range {
            writer.word(low);
            writer.word(high);
        }
        if !self.devices.is_empty() {
            writer.word(self.devices.len() as u32);
            for rule in &self.devices {
                writer.word(u32::from(rule.allow));
                writer.word(rule.kind);
                writer.word(rule.major.unwrap_or(u32::MAX));
                writer.word(rule.minor.unwrap_or(u32::MAX));
                writer.word(rule.access);
            }
        }
        if !self.seccomp.is_empty() {
            writer.word(self.seccomp.len() as u32);
            for insn in &self.seccomp {
                writer.wide(*insn);
            }
        }
        if writer.0.len() > MAX_BYTES {
            return Err(Error::Bounds);
        }
        Ok(writer.0)
    }

    pub fn decode(bytes: &[u8]) -> Result<Self, Error> {
        if bytes.len() > MAX_BYTES {
            return Err(Error::Bounds);
        }
        let mut reader = Reader(bytes);
        if reader.take(8)? != MAGIC {
            return Err(Error::Version);
        }
        let flags = reader.word()?;
        let mut launch = Self {
            flags: flags
                & !(WIRE_OOM_SCORE_ADJ
                    | WIRE_PORT_START
                    | WIRE_PING_GROUP_RANGE
                    | WIRE_DEVICES
                    | WIRE_SECCOMP),
            namespaces: reader.word()?,
            uid: reader.word()?,
            gid: reader.word()?,
            umask: reader.word()?,
            width: reader.word()?,
            height: reader.word()?,
            ..Self::default()
        };
        let argc = reader.count(MAX_STRINGS)?;
        let envc = reader.count(MAX_STRINGS)?;
        let ngroups = reader.count(MAX_STRINGS)?;
        let nmounts = reader.count(MAX_MOUNTS)?;
        let nlimits = reader.count(16)?;
        launch.cwd = reader.string()?;
        launch.hostname = reader.string()?;
        for _ in 0..argc {
            launch.argv.push(reader.string()?);
        }
        for _ in 0..envc {
            launch.env.push(reader.string()?);
        }
        for _ in 0..ngroups {
            launch.groups.push(reader.word()?);
        }
        for _ in 0..nmounts {
            launch.mounts.push(Mount {
                flags: reader.wide()?,
                target: reader.string()?,
                source: reader.string()?,
                kind: reader.string()?,
                data: reader.string()?,
            });
        }
        for _ in 0..nlimits {
            launch.limits.push(ResourceLimit {
                resource: reader.word()?,
                soft: reader.wide()?,
                hard: reader.wide()?,
            });
        }
        launch.capabilities.present = reader.word()?;
        for mask in &mut launch.capabilities.masks {
            *mask = reader.wide()?;
        }
        let nmasked = reader.count(MAX_STRINGS)?;
        let nreadonly = reader.count(MAX_STRINGS)?;
        for _ in 0..nmasked {
            launch.masked_paths.push(reader.string()?);
        }
        for _ in 0..nreadonly {
            launch.readonly_paths.push(reader.string()?);
        }
        if flags & WIRE_OOM_SCORE_ADJ != 0 {
            launch.oom_score_adj = Some(reader.word()? as i32);
        }
        if flags & WIRE_PORT_START != 0 {
            launch.port_start = Some(reader.word()?.try_into().map_err(|_| Error::Policy)?);
        }
        if flags & WIRE_PING_GROUP_RANGE != 0 {
            launch.ping_group_range = Some((reader.word()?, reader.word()?));
        }
        if flags & WIRE_DEVICES != 0 {
            let count = reader.count(MAX_DEVICE_RULES)?;
            if count == 0 {
                return Err(Error::Policy);
            }
            for _ in 0..count {
                let allow = match reader.word()? {
                    0 => false,
                    1 => true,
                    _ => return Err(Error::Policy),
                };
                let kind = reader.word()?;
                let major = reader.word()?;
                let minor = reader.word()?;
                launch.devices.push(DeviceRule {
                    allow,
                    kind,
                    major: (major != u32::MAX).then_some(major),
                    minor: (minor != u32::MAX).then_some(minor),
                    access: reader.word()?,
                });
            }
        }
        if flags & WIRE_SECCOMP != 0 {
            let count = reader.count(MAX_SECCOMP_INSNS)?;
            if count == 0 {
                return Err(Error::Policy);
            }
            for _ in 0..count {
                launch.seccomp.push(reader.wide()?);
            }
        }
        if !reader.0.is_empty() {
            return Err(Error::Trailing);
        }
        launch.validate()?;
        Ok(launch)
    }
}

fn valid_path(path: &str) -> bool {
    path.starts_with('/') && !path.split('/').any(|part| part == "..")
}

fn check_string(value: &str) -> Result<(), Error> {
    if value.len() >= MAX_STRING_BYTES || value.as_bytes().contains(&0) {
        return Err(Error::String);
    }
    Ok(())
}

struct Writer(Vec<u8>);
impl Writer {
    fn word(&mut self, value: u32) {
        self.0.extend_from_slice(&value.to_le_bytes());
    }
    fn wide(&mut self, value: u64) {
        self.0.extend_from_slice(&value.to_le_bytes());
    }
    fn string(&mut self, value: &str) -> Result<(), Error> {
        check_string(value)?;
        if self
            .0
            .len()
            .checked_add(value.len() + 5)
            .is_none_or(|length| length > MAX_BYTES)
        {
            return Err(Error::Bounds);
        }
        self.word(value.len() as u32 + 1);
        self.0.extend_from_slice(value.as_bytes());
        self.0.push(0);
        Ok(())
    }
}

struct Reader<'a>(&'a [u8]);
impl<'a> Reader<'a> {
    fn take(&mut self, length: usize) -> Result<&'a [u8], Error> {
        let result = self.0.get(..length).ok_or(Error::Truncated)?;
        self.0 = &self.0[length..];
        Ok(result)
    }
    fn word(&mut self) -> Result<u32, Error> {
        Ok(u32::from_le_bytes(self.take(4)?.try_into().unwrap()))
    }
    fn wide(&mut self) -> Result<u64, Error> {
        Ok(u64::from_le_bytes(self.take(8)?.try_into().unwrap()))
    }
    fn count(&mut self, maximum: usize) -> Result<usize, Error> {
        let count = self.word()? as usize;
        if count > maximum {
            return Err(Error::Bounds);
        }
        Ok(count)
    }
    fn string(&mut self) -> Result<String, Error> {
        let length = self.count(MAX_STRING_BYTES)?;
        if length == 0 {
            return Err(Error::String);
        }
        let bytes = self.take(length)?;
        if bytes[length - 1] != 0 || bytes[..length - 1].contains(&0) {
            return Err(Error::String);
        }
        core::str::from_utf8(&bytes[..length - 1])
            .map(ToString::to_string)
            .map_err(|_| Error::String)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn example() -> Launch {
        Launch {
            cwd: "/".into(),
            argv: vec!["/bin/echo".into(), "hello".into()],
            env: vec!["LANG=C".into()],
            umask: 0o022,
            ..Launch::default()
        }
    }

    #[test]
    fn wire_roundtrip_and_all_truncations() {
        let plan = example();
        let bytes = plan.encode().unwrap();
        assert_eq!(Launch::decode(&bytes), Ok(plan));
        for end in 0..bytes.len() {
            assert!(Launch::decode(&bytes[..end]).is_err());
        }
        let mut trailing = bytes;
        trailing.push(0);
        assert_eq!(Launch::decode(&trailing), Err(Error::Trailing));
    }

    #[test]
    fn rejects_corrupt_lengths_and_policy_escalation() {
        let mut bytes = example().encode().unwrap();
        bytes[36..40].copy_from_slice(&u32::MAX.to_le_bytes());
        assert_eq!(Launch::decode(&bytes), Err(Error::Bounds));
        let mut plan = example();
        plan.flags = IMMUTABLE_EXEC;
        assert_eq!(plan.encode(), Err(Error::Policy));
        plan.flags = 0;
        plan.capabilities = Capabilities {
            present: 0b00110,
            masks: [0, 0, 1, 0, 0],
        };
        assert_eq!(plan.encode(), Err(Error::Policy));
    }
}
