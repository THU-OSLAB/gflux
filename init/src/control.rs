//! The control directory is the only channel between the manager and init.
//! Records are written atomically; the start gate is a one-byte protocol.
use crate::syscall::check;
use gflux_abi::launch::{self, Launch};
use std::io::{self, Read, Write};
use std::os::fd::{AsRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;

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
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Attachment {
    pub id: u32,
    pub role: String,
    pub target: String,
    pub kind: String,
    pub fstype: String,
    pub readonly: bool,
}

/// The parsed `/gflux-control/attachments.json` document.
#[derive(Clone, Debug, PartialEq, Eq)]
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
    load_from(std::path::Path::new(CONTROL))
}
pub(crate) fn load_from(dir: &std::path::Path) -> io::Result<Launch> {
    let file = std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(dir.join("launch.bin"))
        .map_err(|error| io::Error::other(format!("open: {error}")))?;
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(file.as_raw_fd(), &mut status) } as _,
        "launch fstat",
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFREG
        || status.st_size < 8
        || status.st_size as u64 > launch::MAX_BYTES as u64
    {
        return Err(io::Error::other("launch must be a bounded regular file"));
    }
    let mut bytes = Vec::new();
    file.take(launch::MAX_BYTES as u64 + 1)
        .read_to_end(&mut bytes)
        .map_err(|error| io::Error::other(format!("read: {error}")))?;
    Launch::decode(&bytes).map_err(|error| io::Error::other(error.to_string()))
}

/// Read the start-time network contract as raw JSON.
///
/// The manager creates the file after `created` and before the start gate, so
/// its absence is a launch without the OCI network contract. A present but
/// unreadable file fails the start.
pub fn net_contract() -> io::Result<Option<Vec<u8>>> {
    let file = match std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(NET)
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(None),
        Err(error) => {
            return Err(io::Error::other(format!("open network contract: {error}")));
        }
    };
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(file.as_raw_fd(), &mut status) } as _,
        "network contract fstat",
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFREG
        || status.st_size < 2
        || status.st_size as u64 > NET_MAX_BYTES
    {
        return Err(io::Error::other(
            "network contract must be a bounded regular file",
        ));
    }
    let mut bytes = Vec::new();
    file.take(NET_MAX_BYTES + 1)
        .read_to_end(&mut bytes)
        .map_err(|error| io::Error::other(format!("read network contract: {error}")))?;
    Ok(Some(bytes))
}

/// Read the start-time attachment contract. Absence means the launch has no
/// attachments, which is the normal hostfs root path.
pub fn attachments() -> io::Result<Vec<Attachment>> {
    let file = match std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_NOFOLLOW | libc::O_CLOEXEC | libc::O_NONBLOCK)
        .open(ATTACHMENTS)
    {
        Ok(file) => file,
        Err(error) if error.kind() == io::ErrorKind::NotFound => return Ok(Vec::new()),
        Err(error) => {
            return Err(io::Error::other(format!(
                "open attachments contract: {error}"
            )));
        }
    };
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(file.as_raw_fd(), &mut status) } as _,
        "attachments contract fstat",
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFREG
        || status.st_size < 2
        || status.st_size as u64 > ATTACHMENTS_MAX_BYTES
    {
        return Err(io::Error::other(
            "attachments contract must be a bounded regular file",
        ));
    }
    let mut bytes = Vec::new();
    file.take(ATTACHMENTS_MAX_BYTES + 1)
        .read_to_end(&mut bytes)
        .map_err(|error| io::Error::other(format!("read attachments contract: {error}")))?;
    if bytes.len() as u64 > ATTACHMENTS_MAX_BYTES {
        return Err(io::Error::other(
            "attachments contract must be a bounded regular file",
        ));
    }
    parse_document(&bytes)?.into_attachments()
}

fn object<'a>(
    value: &'a serde_json::Value,
    fields: &[&str],
    context: &str,
) -> io::Result<&'a serde_json::Map<String, serde_json::Value>> {
    let map = value
        .as_object()
        .ok_or_else(|| io::Error::other(format!("{context} must be an object")))?;
    if let Some(key) = map.keys().find(|key| !fields.contains(&key.as_str())) {
        return Err(io::Error::other(format!(
            "{context}: unknown field `{key}`"
        )));
    }
    if let Some(field) = fields.iter().find(|field| !map.contains_key(**field)) {
        return Err(io::Error::other(format!(
            "{context}: missing field `{field}`"
        )));
    }
    Ok(map)
}

fn u32_field(
    map: &serde_json::Map<String, serde_json::Value>,
    field: &str,
    context: &str,
) -> io::Result<u32> {
    let value = map[field]
        .as_u64()
        .ok_or_else(|| io::Error::other(format!("{context}: `{field}` must be an integer")))?;
    u32::try_from(value)
        .map_err(|_| io::Error::other(format!("{context}: `{field}` is out of range")))
}

fn string_field(
    map: &serde_json::Map<String, serde_json::Value>,
    field: &str,
    context: &str,
) -> io::Result<String> {
    map[field]
        .as_str()
        .map(str::to_owned)
        .ok_or_else(|| io::Error::other(format!("{context}: `{field}` must be a string")))
}

fn bool_field(
    map: &serde_json::Map<String, serde_json::Value>,
    field: &str,
    context: &str,
) -> io::Result<bool> {
    map[field]
        .as_bool()
        .ok_or_else(|| io::Error::other(format!("{context}: `{field}` must be a boolean")))
}

/// Decode the strict attachment document schema. Unknown or missing fields are
/// rejected before any resource is mounted.
pub(crate) fn parse_document(bytes: &[u8]) -> io::Result<AttachmentDocument> {
    let value: serde_json::Value = serde_json::from_slice(bytes)
        .map_err(|error| io::Error::other(format!("parse attachments contract: {error}")))?;
    let map = object(&value, &["version", "attachments"], "attachments contract")?;
    let version = u32_field(map, "version", "attachments contract")?;
    let entries = map["attachments"].as_array().ok_or_else(|| {
        io::Error::other("attachments contract: `attachments` must be an array")
    })?;
    let mut attachments = Vec::with_capacity(entries.len());
    for (index, entry) in entries.iter().enumerate() {
        let context = format!("attachments contract attachments[{index}]");
        let item = object(
            entry,
            &["id", "role", "target", "kind", "fstype", "readonly"],
            &context,
        )?;
        attachments.push(Attachment {
            id: u32_field(item, "id", &context)?,
            role: string_field(item, "role", &context)?,
            target: string_field(item, "target", &context)?,
            kind: string_field(item, "kind", &context)?,
            fstype: string_field(item, "fstype", &context)?,
            readonly: bool_field(item, "readonly", &context)?,
        });
    }
    Ok(AttachmentDocument {
        version,
        attachments,
    })
}

pub fn publish(name: &str, contents: &str) -> io::Result<()> {
    let temporary = format!("{CONTROL}/{name}.tmp");
    let mut file = std::fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&temporary)?;
    file.write_all(contents.as_bytes())?;
    file.sync_all()?;
    drop(file);
    std::fs::rename(temporary, format!("{CONTROL}/{name}"))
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
            if let Ok(reason) = std::fs::read_to_string(format!("{CONTROL}/failed")) {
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
    while !std::path::Path::new("/gflux-control/start").try_exists()? {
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
