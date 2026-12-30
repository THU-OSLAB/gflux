//! Device nodes and device access rules as named by the OCI runtime configuration.
use super::admission::container_path;
use super::invalid;
use gflux_abi::launch::{
    self, DEVICE_ALL, DEVICE_BLOCK, DEVICE_CHAR, DEVICE_MKNOD, DEVICE_READ, DEVICE_WRITE,
};
use serde::Deserialize;
use std::io;

/// One `linux.resources.devices` rule translated into [`launch::DeviceRule`].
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
            other => {
                return Err(invalid(format!(
                    "unknown OCI device node type {other:?} for {:?}",
                    self.path
                )));
            }
        };
        // Like runc, ignore file type bits in fileMode; the type field decides.
        let permissions = self.file_mode.unwrap_or(0o666) & !libc::S_IFMT;
        if permissions & !0o7777 != 0 {
            return Err(invalid(format!(
                "invalid OCI device fileMode {permissions:#o} for {:?}",
                self.path
            )));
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
        fn number(field: &str, input: Option<i64>) -> io::Result<Option<u32>> {
            match input {
                None | Some(-1) => Ok(None),
                Some(n) if (0..i64::from(u32::MAX)).contains(&n) => Ok(Some(n as u32)),
                Some(n) => Err(invalid(format!(
                    "invalid OCI device {field} number {n}: expected -1 or 0..{}",
                    u32::MAX
                ))),
            }
        }
        let kind = match self.kind.as_deref().unwrap_or("a") {
            "a" => DEVICE_ALL,
            "b" => DEVICE_BLOCK,
            "c" => DEVICE_CHAR,
            other => return Err(invalid(format!("unknown OCI device rule type {other:?}"))),
        };
        let raw_access = self.access.as_deref().unwrap_or("rwm");
        let mut access = 0;
        for c in raw_access.bytes() {
            access |= match c {
                b'm' => DEVICE_MKNOD,
                b'r' => DEVICE_READ,
                b'w' => DEVICE_WRITE,
                _ => {
                    return Err(invalid(format!(
                        "invalid OCI device access {raw_access:?}: expected subset of 'rwm'"
                    )));
                }
            };
        }
        if access == 0 {
            return Err(invalid("OCI device access must not be empty"));
        }
        Ok(launch::DeviceRule {
            allow: self.allow,
            kind,
            major: number("major", self.major)?,
            minor: number("minor", self.minor)?,
            access,
        })
    }
}
