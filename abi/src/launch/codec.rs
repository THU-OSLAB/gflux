//! Wire encoding and decoding of the bounded launch description.
use super::types::{
    DeviceNode, DeviceRule, Error, Launch, MAGIC, MAX_BYTES, MAX_DEVICE_RULES, MAX_MOUNTS,
    MAX_RLIMITS, MAX_SECCOMP_INSNS, MAX_STRING_BYTES, MAX_STRINGS, Mount, ResourceLimit,
};
use alloc::string::{String, ToString};
use alloc::vec::Vec;

const WIRE_IDMAP: u32 = 1 << 17;
const WIRE_SCHEDULER: u32 = 1 << 13;
const WIRE_IO_PRIORITY: u32 = 1 << 14;
const WIRE_APPARMOR: u32 = 1 << 15;
const WIRE_SELINUX: u32 = 1 << 16;
const WIRE_OOM_SCORE_ADJ: u32 = 32;
const WIRE_PORT_START: u32 = 64;
const WIRE_PING_GROUP_RANGE: u32 = 128;
const WIRE_DEVICES: u32 = 256;
const WIRE_SECCOMP: u32 = 512;
const WIRE_DEVICE_NODES: u32 = 1024;

impl Launch {
    /// Reject inconsistent policy before publishing the launch description.
    pub fn encode(&self) -> Result<Vec<u8>, Error> {
        self.validate()?;
        let mut writer = Writer(MAGIC.to_vec());
        let mut wire_flags = self.flags;
        if self.mounts.iter().any(|m| m.idmap.is_some()) {
            wire_flags |= WIRE_IDMAP;
        }
        if self.scheduler.is_some() {
            wire_flags |= WIRE_SCHEDULER;
        }
        if self.io_priority.is_some() {
            wire_flags |= WIRE_IO_PRIORITY;
        }
        if self.apparmor_profile.is_some() {
            wire_flags |= WIRE_APPARMOR;
        }
        if self.selinux_label.is_some() {
            wire_flags |= WIRE_SELINUX;
        }
        if !self.seccomp.is_empty() {
            wire_flags |= WIRE_SECCOMP;
        }
        if !self.devices.is_empty() {
            wire_flags |= WIRE_DEVICES;
        }
        if !self.device_nodes.is_empty() {
            wire_flags |= WIRE_DEVICE_NODES;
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
            u32::from(self.width),
            u32::from(self.height),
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
        if self.namespaces & super::NEWUSER != 0 {
            writer.string(&self.uid_map)?;
            writer.string(&self.gid_map)?;
        }
        for value in self.argv.iter().chain(&self.env) {
            writer.string(value)?;
        }
        for group in &self.groups {
            writer.word(*group);
        }
        for mount in &self.mounts {
            writer.wide(mount.flags);
            if wire_flags & WIRE_IDMAP != 0 {
                if let Some(m) = &mount.idmap {
                    writer.word(if m.recursive { 2 } else { 1 });
                    writer.string(&m.uid)?;
                    writer.string(&m.gid)?;
                } else {
                    writer.word(0);
                }
            }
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
        writer.wide(self.root_propagation);
        if let Some(s) = &self.scheduler {
            writer.word(s.policy);
            writer.wide(s.flags);
            writer.word(s.nice as u32);
            writer.word(s.priority);
            writer.wide(s.runtime);
            writer.wide(s.deadline);
            writer.wide(s.period);
        }
        if let Some(priority) = self.io_priority {
            writer.word(priority);
        }
        if let Some(profile) = &self.apparmor_profile {
            writer.string(profile)?;
        }
        if let Some(label) = &self.selinux_label {
            writer.string(label)?;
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
        if !self.device_nodes.is_empty() {
            writer.word(self.device_nodes.len() as u32);
            for node in &self.device_nodes {
                writer.string(&node.path)?;
                for word in [node.mode, node.major, node.minor, node.uid, node.gid] {
                    writer.word(word);
                }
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
        if reader.take(MAGIC.len())? != MAGIC {
            return Err(Error::Version);
        }
        let flags = reader.word()?;
        let mut launch = Self {
            flags: flags
                & !(WIRE_OOM_SCORE_ADJ
                    | WIRE_PORT_START
                    | WIRE_PING_GROUP_RANGE
                    | WIRE_DEVICES
                    | WIRE_SECCOMP
                    | WIRE_DEVICE_NODES
                    | WIRE_SCHEDULER
                    | WIRE_IO_PRIORITY
                    | WIRE_APPARMOR
                    | WIRE_SELINUX
                    | WIRE_IDMAP),
            namespaces: reader.word()?,
            uid: reader.word()?,
            gid: reader.word()?,
            umask: reader.word()?,
            width: reader.word()?.try_into().map_err(|_| Error::Bounds)?,
            height: reader.word()?.try_into().map_err(|_| Error::Bounds)?,
            ..Self::default()
        };
        let argc = reader.count(MAX_STRINGS)?;
        let envc = reader.count(MAX_STRINGS)?;
        let ngroups = reader.count(MAX_STRINGS)?;
        let nmounts = reader.count(MAX_MOUNTS)?;
        let nlimits = reader.count(MAX_RLIMITS)?;
        launch.cwd = reader.string()?;
        launch.hostname = reader.string()?;
        if launch.namespaces & super::NEWUSER != 0 {
            launch.uid_map = reader.string()?;
            launch.gid_map = reader.string()?;
        }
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
                idmap: match if flags & WIRE_IDMAP == 0 {
                    0
                } else {
                    reader.word()?
                } {
                    0 => None,
                    mode @ (1 | 2) => Some(super::IdMap {
                        uid: reader.string()?,
                        gid: reader.string()?,
                        recursive: mode == 2,
                    }),
                    _ => return Err(Error::Policy),
                },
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
        launch.root_propagation = reader.wide()?;
        if flags & WIRE_SCHEDULER != 0 {
            launch.scheduler = Some(super::Scheduler {
                policy: reader.word()?,
                flags: reader.wide()?,
                nice: reader.word()? as i32,
                priority: reader.word()?,
                runtime: reader.wide()?,
                deadline: reader.wide()?,
                period: reader.wide()?,
            });
        }
        if flags & WIRE_IO_PRIORITY != 0 {
            launch.io_priority = Some(reader.word()?);
        }
        if flags & WIRE_APPARMOR != 0 {
            launch.apparmor_profile = Some(reader.string()?);
        }
        if flags & WIRE_SELINUX != 0 {
            launch.selinux_label = Some(reader.string()?);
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
        if flags & WIRE_DEVICE_NODES != 0 {
            let count = reader.count(MAX_STRINGS)?;
            if count == 0 {
                return Err(Error::Policy);
            }
            for _ in 0..count {
                launch.device_nodes.push(DeviceNode {
                    path: reader.string()?,
                    mode: reader.word()?,
                    major: reader.word()?,
                    minor: reader.word()?,
                    uid: reader.word()?,
                    gid: reader.word()?,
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

struct Writer(Vec<u8>);
impl Writer {
    fn word(&mut self, value: u32) {
        self.0.extend_from_slice(&value.to_le_bytes());
    }
    fn wide(&mut self, value: u64) {
        self.0.extend_from_slice(&value.to_le_bytes());
    }
    fn string(&mut self, value: &str) -> Result<(), Error> {
        if value.len() >= MAX_STRING_BYTES || value.as_bytes().contains(&0) {
            return Err(Error::String);
        }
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
        let length = self.word()? as usize;
        if length == 0 || length > MAX_STRING_BYTES {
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
    use super::super::types::Capabilities;
    use super::*;
    use alloc::vec;

    fn example() -> Launch {
        Launch {
            cwd: "/".into(),
            argv: vec!["/bin/echo".into(), "hello".into()],
            env: vec!["LANG=C".into()],
            umask: 0o022,
            scheduler: Some(super::super::Scheduler {
                policy: 3,
                nice: -3,
                flags: 1,
                ..Default::default()
            }),
            io_priority: Some(16388),
            apparmor_profile: Some("example".into()),
            namespaces: super::super::NEWUSER,
            uid_map: "0 100000 1\n".into(),
            gid_map: "0 100000 1\n".into(),
            mounts: vec![Mount {
                target: "/mapped".into(),
                idmap: Some(super::super::IdMap {
                    uid: "0 100000 1\n".into(),
                    gid: "0 100000 1\n".into(),
                    recursive: true,
                }),
                ..Mount::default()
            }],
            root_propagation: 0x4000 | 1 << 19,
            device_nodes: vec![DeviceNode {
                path: "/dev/net/tun".into(),
                mode: 0o020_666,
                major: 10,
                minor: 200,
                uid: 0,
                gid: 0,
            }],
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
    fn overlay_roundtrips_with_and_without_an_oom_adjustment() {
        let mut launch = example();
        launch.flags = super::super::ROOT_OVERLAY;
        for score in [None, Some(100)] {
            launch.oom_score_adj = score;
            assert_eq!(Launch::decode(&launch.encode().unwrap()).unwrap(), launch);
        }
    }

    #[test]
    fn terminal_dimensions_must_fit_linux_winsize() {
        let mut launch = example();
        assert_eq!(launch.console_size(), None);
        launch.flags = super::super::TERMINAL;
        assert_eq!(launch.console_size(), Some((0, 0)));
        launch.width = 65535;
        launch.height = 0;
        let bytes = launch.encode().unwrap();
        assert_eq!(Launch::decode(&bytes).unwrap(), launch);
        // GFLXOCI8 stores each dimension in a little-endian 32-bit word.
        assert_eq!(&bytes[28..36], &[255, 255, 0, 0, 0, 0, 0, 0]);
        for offset in [28, 32] {
            let mut invalid = bytes.clone();
            invalid[offset..offset + 4].copy_from_slice(&65536u32.to_le_bytes());
            assert_eq!(Launch::decode(&invalid), Err(Error::Bounds));
        }
    }

    #[test]
    fn user_maps_require_a_private_namespace_and_both_maps() {
        let mut launch = example();
        launch.namespaces = 0;
        assert_eq!(launch.encode(), Err(Error::Policy));
        launch.namespaces = super::super::NEWUSER;
        launch.gid_map.clear();
        assert_eq!(launch.encode(), Err(Error::Policy));
        launch.uid_map.clear();
        assert_eq!(launch.encode(), Err(Error::Policy));
        launch.namespaces = 0;
        assert_eq!(Launch::decode(&launch.encode().unwrap()).unwrap(), launch);
        launch.mounts[0].idmap.as_mut().unwrap().uid.clear();
        assert_eq!(launch.encode(), Err(Error::Policy));
    }

    #[test]
    fn rejects_corrupt_lengths_and_policy_escalation() {
        let mut bytes = example().encode().unwrap();
        bytes[36..40].copy_from_slice(&u32::MAX.to_le_bytes());
        assert_eq!(Launch::decode(&bytes), Err(Error::Bounds));
        let mut plan = example();
        plan.cwd = "relative".into();
        assert_eq!(plan.validate(), Err(Error::Policy));
        plan.cwd = "/work/../outside".into();
        assert_eq!(plan.encode(), Err(Error::Policy));
        plan.cwd = "/".into();
        plan.device_nodes[0].mode = 0o100_644;
        assert_eq!(plan.validate(), Err(Error::Policy));
        plan.device_nodes.clear();
        plan.root_propagation = 1 << 19 | 1 << 20;
        assert_eq!(plan.encode(), Err(Error::Bounds));
        plan.root_propagation = 0;
        plan.capabilities = Capabilities {
            present: 0b00110,
            masks: [0, 0, 1, 0, 0],
        };
        assert_eq!(plan.encode(), Err(Error::Policy));
    }
}
