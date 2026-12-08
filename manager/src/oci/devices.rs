//! Device nodes and device access rules as named by the OCI runtime configuration.
use super::admission::container_path;
use super::invalid;
use gflux_abi::launch;
use serde::Deserialize;
use std::io;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct DevicePolicy {
    pub(super) allow: bool,
    #[serde(rename = "type")]
    pub(super) kind: Option<String>,
    pub(super) major: Option<i64>,
    pub(super) minor: Option<i64>,
    pub(super) access: Option<String>,
}

/// One `linux.devices` entry. The node is created inside the guest, so its
/// numbers name a guest kernel device, never a host one.
#[derive(Deserialize)]
#[serde(deny_unknown_fields, rename_all = "camelCase")]
pub(super) struct DeviceNode {
    path: String,
    #[serde(rename = "type")]
    kind: String,
    #[serde(default)]
    major: u32,
    #[serde(default)]
    minor: u32,
    file_mode: Option<u32>,
    #[serde(default)]
    uid: u32,
    #[serde(default)]
    gid: u32,
}

impl DeviceNode {
    pub(super) fn normalize(self) -> io::Result<launch::DeviceNode> {
        container_path(&self.path)?;
        let kind = match &*self.kind {
            "c" | "u" => libc::S_IFCHR,
            "b" => libc::S_IFBLK,
            "p" => libc::S_IFIFO,
            _ => return Err(invalid("unknown OCI device node type")),
        };
        // Like runc, ignore file type bits in fileMode; the type field decides.
        let permissions = self.file_mode.unwrap_or(0o666) & !libc::S_IFMT;
        if permissions & !0o7777 != 0 {
            return Err(invalid("invalid OCI device fileMode"));
        }
        Ok(launch::DeviceNode {
            path: self.path,
            mode: kind | permissions,
            major: self.major,
            minor: self.minor,
            uid: self.uid,
            gid: self.gid,
        })
    }
}

impl DevicePolicy {
    pub(super) fn normalize(self) -> io::Result<launch::DeviceRule> {
        fn number(input: Option<i64>) -> io::Result<Option<u32>> {
            match input {
                None | Some(-1) => Ok(None),
                Some(n) if (0..i64::from(u32::MAX)).contains(&n) => Ok(Some(n as u32)),
                _ => Err(invalid("invalid OCI device number")),
            }
        }
        let kind = match self.kind.as_deref().unwrap_or("a") {
            "a" => 0,
            "b" => 1,
            "c" => 2,
            _ => return Err(invalid("unknown OCI device type")),
        };
        let mut access = 0;
        for c in self.access.as_deref().unwrap_or("rwm").bytes() {
            access |= match c {
                b'm' => 1,
                b'r' => 2,
                b'w' => 4,
                _ => return Err(invalid("invalid OCI device access")),
            };
        }
        if access == 0 {
            return Err(invalid("empty OCI device access"));
        }
        Ok(launch::DeviceRule {
            allow: self.allow,
            kind,
            major: number(self.major)?,
            minor: number(self.minor)?,
            access,
        })
    }
}
