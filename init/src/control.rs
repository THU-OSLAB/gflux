//! The control directory is the only channel between the manager and init.
//! Records are written atomically; the start gate is a one-byte protocol.
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::mem::zeroed;
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;

use gflux_abi::launch::{self, Launch};

use crate::syscall::check;

pub const CONTROL: &str = "/gflux-control";

/// The start-time network contract the manager writes before the start gate.
const NET: &str = "/gflux-control/net.json";
const NET_MAX_BYTES: u64 = 64 * 1024;

/// The resource attachment contract written before an overlay root starts.
const ATTACHMENTS: &str = "/gflux-control/attachments.json";
const ATTACHMENTS_MAX_BYTES: u64 = 64 * 1024;
const ATTACHMENTS_VERSION: u32 = 1;

/// One resource attachment declared by the manager. The attachment ID resolves
/// to a block device registered in this guest; no host identity crosses the
/// control file.
#[derive(Clone, Debug, PartialEq, Eq, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Attachment {
    pub id: u32,
    pub role: String,
    pub target: String,
    pub kind: String,
    pub fstype: String,
    pub readonly: bool,
}

/// The parsed `/gflux-control/attachments.json` document.
#[derive(Clone, Debug, PartialEq, Eq, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub(crate) struct AttachmentDocument {
    pub(crate) version: u32,
    pub(crate) attachments: Vec<Attachment>,
}

impl AttachmentDocument {
    fn into_attachments(self) -> io::Result<Vec<Attachment>> {
        if self.version != ATTACHMENTS_VERSION {
            return Err(io::Error::other(format!(
                "unsupported attachments contract version: {}",
                self.version
            )));
        }
        Ok(self.attachments)
    }
}

/// Read and decode the bounded launch description published by the manager.
pub fn load() -> io::Result<Launch> {
    load_from(Path::new(CONTROL))
}
pub(crate) fn load_from(dir: &Path) -> io::Result<Launch> {
    let bytes = read_contract(
        &dir.join("launch.bin"),
        8,
        launch::MAX_BYTES as u64,
        "launch",
    )?
    .ok_or_else(|| io::Error::other("launch file is missing"))?;
    Launch::decode(&bytes).map_err(|error| io::Error::other(error.to_string()))
}

/// Read one bounded regular control file without following symlinks.
fn read_contract(
    path: &Path,
    minimum: u64,
    maximum: u64,
    what: &str,
) -> io::Result<Option<Vec<u8>>> {
    let file = match OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(path)
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(io::Error::other(format!("open {what}: {error}"))),
    };
    let mut status: libc::stat = unsafe { zeroed() };
    check(
        unsafe { libc::fstat(file.as_raw_fd(), &mut status) } as _,
        &format!("{what} fstat"),
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFREG
        || status.st_size < minimum as i64
        || status.st_size as u64 > maximum
    {
        return Err(io::Error::other(format!(
            "{what} must be a bounded regular file"
        )));
    }
    let mut bytes = Vec::new();
    file.take(maximum + 1)
        .read_to_end(&mut bytes)
        .map_err(|error| io::Error::other(format!("read {what}: {error}")))?;
    if bytes.len() as u64 > maximum {
        return Err(io::Error::other(format!(
            "{what} must be a bounded regular file"
        )));
    }
    Ok(Some(bytes))
}

/// Read the start-time network contract as raw JSON.
///
/// The manager creates the file after `created` and before the start gate, so
/// its absence is a launch without the OCI network contract.
pub fn net_contract() -> io::Result<Option<Vec<u8>>> {
    read_contract(Path::new(NET), 2, NET_MAX_BYTES, "network contract")
}

/// Read the start-time attachment contract. Absence means the launch has no
/// attachments, which is the normal hostfs root path.
pub fn attachments() -> io::Result<Vec<Attachment>> {
    let Some(bytes) = read_contract(
        Path::new(ATTACHMENTS),
        2,
        ATTACHMENTS_MAX_BYTES,
        "attachments contract",
    )?
    else {
        return Ok(Vec::new());
    };
    parse_document(&bytes)?.into_attachments()
}

/// Decode the strict attachment document schema. Unknown or missing fields are
/// rejected before any resource is mounted.
pub(crate) fn parse_document(bytes: &[u8]) -> io::Result<AttachmentDocument> {
    serde_json::from_slice(bytes)
        .map_err(|error| io::Error::other(format!("parse attachments contract: {error}")))
}

pub fn publish(name: &str, contents: &str) -> io::Result<()> {
    let temporary = format!("{CONTROL}/{name}.tmp");
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&temporary)?;
    file.write_all(contents.as_bytes())?;
    file.sync_all()?;
    drop(file);
    fs::rename(temporary, format!("{CONTROL}/{name}"))
}

fn gate_byte(fd: i32, byte: u8, send: bool) -> io::Result<()> {
    let mut value = byte;
    loop {
        let n = unsafe {
            if send {
                libc::send(fd, (&value as *const u8).cast(), 1, libc::MSG_NOSIGNAL)
            } else {
                libc::read(fd, (&mut value as *mut u8).cast(), 1)
            }
        };
        if n == 1 && value == byte {
            return Ok(());
        }
        if n >= 0 {
            if let Ok(reason) = fs::read_to_string(format!("{CONTROL}/failed")) {
                return Err(io::Error::other(reason));
            }
            return Err(io::Error::other(format!(
                "incomplete application start handshake: expected {byte:#04x}, read {value:#04x}"
            )));
        }
        let error = io::Error::last_os_error();
        if error.kind() != io::ErrorKind::Interrupted {
            return Err(error);
        }
    }
}

/// Acknowledge the created container, then wait for the manager's start gate.
/// The workload stays blocked until `release_start` sends its acknowledgement.
pub fn await_start(fd: i32) -> io::Result<()> {
    gate_byte(fd, b'R', false)?;
    publish("created", "created\n")?;
    let mut wait = libc::pollfd {
        fd,
        events: libc::POLLIN,
        revents: 0,
    };
    while !Path::new("/gflux-control/start").try_exists()? {
        let n = unsafe { libc::poll(&mut wait, 1, 20) };
        if n > 0 {
            return Err(io::Error::other("created process exited before start"));
        }
        if n < 0 && io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}

/// Release the workload after the start-time host resources are installed.
pub fn release_start(fd: i32) -> io::Result<()> {
    gate_byte(fd, b'S', true)
}

/// Release the application from the created gate and wait for the start gate.
pub fn child_start(fd: i32) -> io::Result<()> {
    gate_byte(fd, b'R', true)?;
    gate_byte(fd, b'S', false)
}

/// Wait for the child's EOF acknowledgement of a successful exec.
pub fn await_exec(fd: &OwnedFd) -> io::Result<()> {
    let mut byte = 0u8;
    let got = loop {
        let got = unsafe { libc::read(fd.as_raw_fd(), (&mut byte as *mut u8).cast(), 1) };
        if got < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        break got;
    };
    if got != 0 {
        return Err(io::Error::other("application setup or exec failed"));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    const VALID: &[u8] = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
        "target":"/gflux-upper","kind":"block","fstype":"ext4","readonly":false}]}"#;

    #[test]
    fn parses_attachment_document() {
        let document = parse_document(VALID).unwrap();
        assert_eq!(document.version, 1);
        assert_eq!(
            document.attachments,
            [Attachment {
                id: 1,
                role: "upper".into(),
                target: "/gflux-upper".into(),
                kind: "block".into(),
                fstype: "ext4".into(),
                readonly: false,
            }]
        );
        assert_eq!(document.into_attachments().unwrap().len(), 1);
    }

    #[test]
    fn rejects_unknown_and_missing_attachment_fields() {
        let unknown = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4",
            "readonly":false,"device":8}]}"#;
        assert!(parse_document(unknown).is_err());
        let missing = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4"}]}"#;
        assert!(parse_document(missing).is_err());
        let mistyped = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4",
            "readonly":"false"}]}"#;
        assert!(parse_document(mistyped).is_err());
    }

    #[test]
    fn rejects_unsupported_attachment_versions() {
        let document = parse_document(br#"{"version":2,"attachments":[]}"#).unwrap();
        assert!(document.into_attachments().is_err());
    }
}
