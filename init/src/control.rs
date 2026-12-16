//! The control directory is the only channel between the manager and init.
//! Records are written atomically; the start gate is a one-byte protocol.
use rustix::event::{PollFd, PollFlags, Timespec, poll};
use rustix::fs::{Mode, OFlags, fstat, open};
use rustix::io::Errno;
use rustix::net::{SendFlags, send};
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::os::fd::{BorrowedFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;

use gflux_abi::launch::{self, Launch};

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
    let file = match open(
        path,
        OFlags::RDONLY | OFlags::CLOEXEC | OFlags::NOFOLLOW | OFlags::NONBLOCK,
        Mode::empty(),
    ) {
        Ok(file) => std::fs::File::from(file),
        Err(Errno::NOENT) => return Ok(None),
        Err(error) => return Err(io::Error::other(format!("open {what}: {error}"))),
    };
    let status =
        fstat(&file).map_err(|error| io::Error::other(format!("{what} fstat: {error}")))?;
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

pub(crate) fn security_policy(kind: &str) -> io::Result<Option<Vec<u8>>> {
    read_contract(
        &Path::new(CONTROL).join(format!("{kind}.policy")),
        1,
        64 * 1024 * 1024,
        "security policy",
    )
}

pub(crate) fn create_hooks() -> io::Result<gflux_hooks::ContainerHooks> {
    let bytes = read_contract(
        Path::new("/gflux-control/container-hooks.json"),
        2,
        2 * launch::MAX_BYTES as u64,
        "container hooks",
    )?
    .ok_or_else(|| io::Error::other("missing container hooks"))?;
    let hooks: gflux_hooks::ContainerHooks = serde_json::from_slice(&bytes)?;
    publish("hooks-ready", "ready")?;
    while !Path::new("/gflux-control/hooks-done").try_exists()? {
        std::thread::sleep(std::time::Duration::from_millis(10));
    }
    let state = hooks
        .identity
        .state(gflux_hooks::Phase::Creating, std::process::id() as i32);
    for hook in &hooks.create_container {
        hook.run(&state)?;
    }
    Ok(hooks)
}

/// Read the resource contract required by a standalone launch.
pub(crate) fn resources() -> io::Result<gflux_abi::boot::CgroupResources> {
    let bytes = read_contract(
        Path::new("/gflux-control/resources.json"),
        2,
        65536,
        "resources",
    )?
    .ok_or_else(|| io::Error::other("resource policy is missing"))?;
    Ok(serde_json::from_slice(&bytes)?)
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

fn gate_byte(fd: BorrowedFd<'_>, byte: u8, send_byte: bool) -> io::Result<()> {
    let mut value = byte;
    loop {
        let result = if send_byte {
            send(fd, &[value], SendFlags::NOSIGNAL)
        } else {
            rustix::io::read(fd, std::slice::from_mut(&mut value))
        };
        match result {
            Ok(1) if value == byte => return Ok(()),
            Ok(_) => {
                if let Ok(reason) = fs::read_to_string(format!("{CONTROL}/failed")) {
                    return Err(io::Error::other(reason));
                }
                return Err(io::Error::other(format!(
                    "incomplete application start handshake: expected {byte:#04x}, read {value:#04x}"
                )));
            }
            Err(Errno::INTR) => {}
            Err(error) => return Err(error.into()),
        }
    }
}

/// Acknowledge the created container, then wait for the manager's start gate.
/// The workload stays blocked until `release_start` sends its acknowledgement.
pub fn await_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'R', false)?;
    publish("created", "created\n")?;
    let timeout = Timespec {
        tv_sec: 0,
        tv_nsec: 20_000_000,
    };
    while !Path::new("/gflux-control/start").try_exists()? {
        let mut wait = PollFd::from_borrowed_fd(fd, PollFlags::IN);
        match poll(std::slice::from_mut(&mut wait), Some(&timeout)) {
            Ok(0) => {}
            Ok(_) => return Err(io::Error::other("created process exited before start")),
            Err(Errno::INTR) => {}
            Err(error) => return Err(error.into()),
        }
    }
    Ok(())
}

/// Release the workload after the start-time host resources are installed.
pub fn release_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'S', true)
}

/// Release the application from the created gate and wait for the start gate.
pub fn child_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'R', true)?;
    gate_byte(fd, b'S', false)
}

/// Wait for the child's EOF acknowledgement of a successful exec.
pub fn await_exec(fd: &OwnedFd) -> io::Result<()> {
    let mut byte = 0u8;
    loop {
        match rustix::io::read(fd, std::slice::from_mut(&mut byte)) {
            Ok(0) => return Ok(()),
            Ok(_) => return Err(io::Error::other("application setup or exec failed")),
            Err(Errno::INTR) => continue,
            Err(_) => return Err(io::Error::other("application setup or exec failed")),
        }
    }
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
