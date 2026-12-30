//! The control directory is the only channel between the manager and init.
//! Records are written atomically; the start gate is a one-byte protocol.
use gflux_abi::boot::control::{
    ATTACHMENTS_FILE, CONTROL_MOUNT, HOOKS_FILE, LAUNCH_FILE, MARKER_CREATED, MARKER_FAILED,
    MARKER_HOOKS_DONE, MARKER_HOOKS_READY, MARKER_START, NET_FILE, RESOURCES_FILE,
};
use gflux_abi::boot::{ATTACHMENTS_VERSION, Attachment, AttachmentDocument};
use gflux_abi::launch::{self, Launch};
use rustix::event::{PollFd, PollFlags, Timespec, poll};
use rustix::fs::{Mode, OFlags, fstat, open};
use rustix::io::Errno;
use rustix::net::{SendFlags, send};
use std::fs::{self, OpenOptions};
use std::io::{self, Read, Write};
use std::os::fd::{BorrowedFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};

/// Minimum valid JSON object (`{}`) size in bytes.
const JSON_MIN_BYTES: u64 = 2;
const NET_MAX_BYTES: u64 = 64 * 1024;
const ATTACHMENTS_MAX_BYTES: u64 = 64 * 1024;
const RESOURCES_MAX_BYTES: u64 = 64 * 1024;
const POLICY_MAX_BYTES: u64 = 64 * 1024 * 1024;

#[derive(Clone, Copy)]
enum GateOp {
    Send,
    Recv,
}

fn control_path(name: &str) -> PathBuf {
    Path::new(CONTROL_MOUNT).join(name)
}

/// Read and decode the bounded launch description published by the manager.
pub fn load() -> io::Result<Launch> {
    load_from(Path::new(CONTROL_MOUNT))
}

/// Read and decode [`LAUNCH_FILE`] from an arbitrary control directory `dir`.
pub(crate) fn load_from(dir: &Path) -> io::Result<Launch> {
    let bytes = read_contract(
        &dir.join(LAUNCH_FILE),
        JSON_MIN_BYTES,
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

/// Read an optional compiled guest LSM policy (`apparmor.policy` or `selinux.policy`).
pub(crate) fn security_policy(kind: &str) -> io::Result<Option<Vec<u8>>> {
    read_contract(
        &control_path(&format!("{kind}.policy")),
        1,
        POLICY_MAX_BYTES,
        "security policy",
    )
}

/// Load container hooks, wait for host `createRuntime` hooks, and run `createContainer` hooks.
pub(crate) fn create_hooks() -> io::Result<gflux_hooks::ContainerHooks> {
    let bytes = read_contract(
        &control_path(HOOKS_FILE),
        JSON_MIN_BYTES,
        2 * launch::MAX_BYTES as u64,
        "container hooks",
    )?
    .ok_or_else(|| io::Error::other("missing container hooks"))?;
    let hooks: gflux_hooks::ContainerHooks = serde_json::from_slice(&bytes)?;
    publish(MARKER_HOOKS_READY, "ready")?;
    let done = control_path(MARKER_HOOKS_DONE);
    while !done.try_exists()? {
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

/// Read the cgroup resource contract required by a standalone launch.
pub(crate) fn resources() -> io::Result<gflux_abi::boot::CgroupResources> {
    let bytes = read_contract(
        &control_path(RESOURCES_FILE),
        JSON_MIN_BYTES,
        RESOURCES_MAX_BYTES,
        "resources",
    )?
    .ok_or_else(|| io::Error::other("resource policy is missing"))?;
    Ok(serde_json::from_slice(&bytes)?)
}

/// Read the start-time network contract as raw JSON.
///
/// The manager creates the file after `created` and before the start gate, so
/// its absence indicates a launch without an OCI network contract.
pub fn net_contract() -> io::Result<Option<Vec<u8>>> {
    read_contract(
        &control_path(NET_FILE),
        JSON_MIN_BYTES,
        NET_MAX_BYTES,
        "network contract",
    )
}

/// Read the start-time attachment contract. Absence means the launch has no
/// attachments, which is the normal hostfs root path.
pub fn attachments() -> io::Result<Vec<Attachment>> {
    let Some(bytes) = read_contract(
        &control_path(ATTACHMENTS_FILE),
        JSON_MIN_BYTES,
        ATTACHMENTS_MAX_BYTES,
        "attachments contract",
    )?
    else {
        return Ok(Vec::new());
    };
    parse_attachments(&bytes)
}

fn parse_attachments(bytes: &[u8]) -> io::Result<Vec<Attachment>> {
    let document: AttachmentDocument = serde_json::from_slice(bytes)
        .map_err(|error| io::Error::other(format!("parse attachments contract: {error}")))?;
    if document.version != ATTACHMENTS_VERSION {
        return Err(io::Error::other(format!(
            "unsupported attachments contract version: {}",
            document.version
        )));
    }
    Ok(document.attachments)
}

fn write_staged(dir: &Path, name: &str, contents: &str) -> io::Result<PathBuf> {
    let temporary = dir.join(format!("{name}.{}.tmp", std::process::id()));
    let mut file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&temporary)?;
    if let Err(error) = file
        .write_all(contents.as_bytes())
        .and_then(|()| file.sync_all())
    {
        drop(file);
        let _ = fs::remove_file(&temporary);
        return Err(error);
    }
    Ok(temporary)
}

/// Atomically publish `contents` to a control marker file via stage-and-rename.
pub fn publish(name: &str, contents: &str) -> io::Result<()> {
    let dir = Path::new(CONTROL_MOUNT);
    let temporary = write_staged(dir, name, contents)?;
    let result = fs::rename(&temporary, dir.join(name));
    if result.is_err() {
        let _ = fs::remove_file(&temporary);
    }
    result
}

/// Publish `/gflux-control/failed` only if no failure has already been recorded.
pub fn publish_failure(contents: &str) -> io::Result<()> {
    publish_if_absent(Path::new(CONTROL_MOUNT), MARKER_FAILED, contents)
}

fn publish_if_absent(dir: &Path, name: &str, contents: &str) -> io::Result<()> {
    let target = dir.join(name);
    if target.try_exists()? {
        return Ok(());
    }
    let temporary = write_staged(dir, name, contents)?;
    let result = fs::hard_link(&temporary, &target);
    let _ = fs::remove_file(&temporary);
    match result {
        Ok(()) => Ok(()),
        Err(error) if error.kind() == io::ErrorKind::AlreadyExists => Ok(()),
        Err(error) => Err(error),
    }
}

fn recorded_failure() -> Option<io::Error> {
    let reason = fs::read_to_string(control_path(MARKER_FAILED)).ok()?;
    let trimmed = reason.trim_end_matches('\n');
    (!trimmed.is_empty()).then(|| io::Error::other(trimmed))
}

fn gate_byte(fd: BorrowedFd<'_>, byte: u8, op: GateOp) -> io::Result<()> {
    let mut value = byte;
    loop {
        let result = match op {
            GateOp::Send => send(fd, &[value], SendFlags::NOSIGNAL),
            GateOp::Recv => rustix::io::read(fd, std::slice::from_mut(&mut value)),
        };
        match result {
            Ok(1) if value == byte => return Ok(()),
            Ok(_) => {
                if let Some(error) = recorded_failure() {
                    return Err(error);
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
/// The workload stays blocked until [`release_start`] sends its acknowledgement.
pub fn await_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'R', GateOp::Recv)?;
    publish(MARKER_CREATED, "created\n")?;
    let timeout = Timespec {
        tv_sec: 0,
        tv_nsec: 20_000_000,
    };
    let start_marker = control_path(MARKER_START);
    while !start_marker.try_exists()? {
        let mut wait = PollFd::from_borrowed_fd(fd, PollFlags::IN);
        match poll(std::slice::from_mut(&mut wait), Some(&timeout)) {
            Ok(0) => {}
            Ok(_) => {
                return Err(recorded_failure()
                    .unwrap_or_else(|| io::Error::other("created process exited before start")));
            }
            Err(Errno::INTR) => {}
            Err(error) => return Err(error.into()),
        }
    }
    Ok(())
}

/// Release the workload after the start-time host resources are installed.
pub fn release_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'S', GateOp::Send)
}

/// Signal readiness at the created gate and block until the start gate opens.
pub fn child_start(fd: BorrowedFd<'_>) -> io::Result<()> {
    gate_byte(fd, b'R', GateOp::Send)?;
    gate_byte(fd, b'S', GateOp::Recv)
}

/// Wait for the child's `O_CLOEXEC` EOF acknowledgement of a successful exec.
pub fn await_exec(fd: OwnedFd) -> io::Result<()> {
    let mut byte = 0u8;
    loop {
        match rustix::io::read(&fd, std::slice::from_mut(&mut byte)) {
            Ok(0) => return Ok(()),
            Err(Errno::INTR) => continue,
            Ok(_) | Err(_) => {
                return Err(recorded_failure()
                    .unwrap_or_else(|| io::Error::other("application setup or exec failed")));
            }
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
        assert_eq!(
            parse_attachments(VALID).unwrap(),
            [Attachment {
                id: 1,
                role: "upper".into(),
                target: "/gflux-upper".into(),
                kind: "block".into(),
                fstype: "ext4".into(),
                readonly: false,
            }]
        );
    }

    #[test]
    fn rejects_unknown_and_missing_attachment_fields() {
        let unknown = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4",
            "readonly":false,"device":8}]}"#;
        assert!(parse_attachments(unknown).is_err());
        let missing = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4"}]}"#;
        assert!(parse_attachments(missing).is_err());
        let mistyped = br#"{"version":1,"attachments":[{"id":1,"role":"upper",
            "target":"/gflux-upper","kind":"block","fstype":"ext4",
            "readonly":"false"}]}"#;
        assert!(parse_attachments(mistyped).is_err());
    }

    #[test]
    fn rejects_unsupported_attachment_versions() {
        assert!(parse_attachments(br#"{"version":2,"attachments":[]}"#).is_err());
    }

    #[test]
    fn publish_if_absent_preserves_existing_record() {
        let dir = std::env::temp_dir().join(format!("gflux-control-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        publish_if_absent(&dir, MARKER_FAILED, "child error\n").unwrap();
        publish_if_absent(&dir, MARKER_FAILED, "parent fallback\n").unwrap();
        assert_eq!(
            fs::read_to_string(dir.join(MARKER_FAILED)).unwrap(),
            "child error\n"
        );
        let _ = fs::remove_dir_all(&dir);
    }
}
