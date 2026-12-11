//! Resource attachments mounted into the guest before the overlay root is
//! assembled. The manager names an attachment ID; this guest resolves it to
//! its own registered block device and verifies the filesystem superblock
//! before publishing any mounted data.
use crate::control::{self, Attachment};
use crate::{mount, syscall};
use std::collections::HashSet;
use std::fs::OpenOptions;
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::{FileExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::sync::OnceLock;

const MAX_ATTACHMENTS: usize = 8;
const EXT4_MAGIC: u16 = 0xef53;
const EXT4_MAGIC_OFFSET: usize = 1024 + 56;
const SUPERBLOCK_READ_BYTES: usize = 2048;

struct MountedAttachments {
    upper: Option<String>,
    targets: Vec<String>,
}

// Prepared in the parent before fork; the child inherits the immutable state
// and the parent uses it again to flush and unmount at exit.
static STATE: OnceLock<MountedAttachments> = OnceLock::new();

/// Validate the attachment contract and mount every attachment. The caller
/// runs this once in the parent before forking the workload.
pub(crate) fn prepare(overlay: bool) -> io::Result<()> {
    if STATE.get().is_some() {
        return Err(io::Error::other("attachments prepared more than once"));
    }
    let attachments = control::attachments()?;
    validate(overlay, &attachments)?;
    let mut targets = Vec::with_capacity(attachments.len());
    for attachment in &attachments {
        if let Err(error) = mount_attachment(attachment, &mut targets) {
            for target in targets.iter().rev() {
                let _ = unmount(target);
            }
            return Err(error);
        }
    }
    let upper = overlay.then(|| attachments[0].target.clone());
    STATE
        .set(MountedAttachments { upper, targets })
        .map_err(|_| io::Error::other("attachments prepared more than once"))
}

/// The directory where the validated upper attachment is mounted.
pub(crate) fn upper_target() -> io::Result<&'static str> {
    STATE
        .get()
        .and_then(|state| state.upper.as_deref())
        .ok_or_else(|| io::Error::other("overlay root has no upper attachment"))
}

/// Flush and unmount every attachment mounted for this launch.
pub(crate) fn finish() -> io::Result<()> {
    let Some(state) = STATE.get() else {
        return Ok(());
    };
    for target in state.targets.iter().rev() {
        flush_and_unmount(target)?;
    }
    Ok(())
}

fn validate(overlay: bool, attachments: &[Attachment]) -> io::Result<()> {
    if !overlay {
        if !attachments.is_empty() {
            return Err(io::Error::other(
                "unexpected attachments without overlay root",
            ));
        }
        return Ok(());
    }
    if attachments.len() > MAX_ATTACHMENTS {
        return Err(io::Error::other(format!(
            "too many attachments: {}",
            attachments.len()
        )));
    }
    let mut ids = HashSet::new();
    for attachment in attachments {
        if attachment.id == 0 || !ids.insert(attachment.id) {
            return Err(io::Error::other(
                "attachment ids must be positive and unique",
            ));
        }
        if attachment.role != "upper" {
            return Err(io::Error::other(format!(
                "unsupported attachment role: {}",
                attachment.role
            )));
        }
        if attachment.kind != "block" {
            return Err(io::Error::other(format!(
                "unsupported attachment kind: {}",
                attachment.kind
            )));
        }
        if attachment.fstype != "ext4" {
            return Err(io::Error::other("unsupported attachment fstype"));
        }
        if attachment.readonly {
            return Err(io::Error::other("upper attachment must be writable"));
        }
        validate_target(&attachment.target)?;
    }
    if attachments.len() != 1 {
        return Err(io::Error::other(
            "overlay root requires exactly one upper attachment",
        ));
    }
    Ok(())
}

fn validate_target(target: &str) -> io::Result<()> {
    let invalid = || io::Error::other(format!("invalid attachment target: {target}"));
    if !target.starts_with('/') || target == "/" || target.contains('\0') {
        return Err(invalid());
    }
    let mut first = None;
    for (index, component) in target[1..].split('/').enumerate() {
        if component.is_empty() || component == "." || component == ".." {
            return Err(invalid());
        }
        if index == 0 {
            first = Some(component);
        }
    }
    if matches!(first, Some("proc" | "sys" | "dev")) {
        return Err(invalid());
    }
    Ok(())
}

fn device_name(id: u32) -> String {
    format!("gfluxblk{id}")
}

fn parse_dev_numbers(text: &str) -> io::Result<(u32, u32)> {
    let line = text.trim();
    let (major, minor) = line
        .split_once(':')
        .ok_or_else(|| io::Error::other(format!("invalid device numbers: {line}")))?;
    let major = major
        .parse::<u32>()
        .map_err(|_| io::Error::other(format!("invalid device major: {line}")))?;
    let minor = minor
        .parse::<u32>()
        .map_err(|_| io::Error::other(format!("invalid device minor: {line}")))?;
    Ok((major, minor))
}

fn resolve_device(id: u32) -> io::Result<PathBuf> {
    resolve_device_from(Path::new("/sys"), Path::new("/dev"), id)
}

fn resolve_device_from(sys_root: &Path, dev_root: &Path, id: u32) -> io::Result<PathBuf> {
    let name = device_name(id);
    let sysfs = sys_root.join("block").join(&name).join("dev");
    let text = std::fs::read_to_string(&sysfs).map_err(|error| {
        io::Error::other(format!(
            "read attachment device {}: {error}",
            sysfs.display()
        ))
    })?;
    let (major, minor) = parse_dev_numbers(&text)
        .map_err(|error| io::Error::other(format!("attachment device {name}: {error}")))?;
    let device = dev_root.join(&name);
    let path = syscall::string(device.to_string_lossy().as_ref())?;
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    syscall::check(
        unsafe { libc::stat(path.as_ptr(), &mut status) } as _,
        &format!("stat attachment device {}", device.display()),
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFBLK {
        return Err(io::Error::other(format!(
            "attachment device {} is not a block device",
            device.display()
        )));
    }
    if status.st_rdev != libc::makedev(major, minor) {
        return Err(io::Error::other(format!(
            "attachment device {} identity mismatch: expected {major}:{minor}",
            device.display()
        )));
    }
    Ok(device)
}

fn check_ext4_magic(header: &[u8]) -> io::Result<()> {
    let magic = header
        .get(EXT4_MAGIC_OFFSET..EXT4_MAGIC_OFFSET + 2)
        .ok_or_else(|| io::Error::other("attachment filesystem type mismatch"))?;
    if u16::from_le_bytes([magic[0], magic[1]]) != EXT4_MAGIC {
        return Err(io::Error::other("attachment filesystem type mismatch"));
    }
    Ok(())
}

fn verify_filesystem_type(device: &Path) -> io::Result<()> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC)
        .open(device)
        .map_err(|error| {
            io::Error::other(format!(
                "open attachment device {}: {error}",
                device.display()
            ))
        })?;
    let mut header = [0u8; SUPERBLOCK_READ_BYTES];
    let mut filled = 0;
    while filled < header.len() {
        match file.read_at(&mut header[filled..], filled as u64) {
            Ok(0) => {
                return Err(io::Error::other(format!(
                    "short read from attachment device {}",
                    device.display()
                )));
            }
            Ok(count) => filled += count,
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => {
                return Err(io::Error::other(format!(
                    "read attachment device {}: {error}",
                    device.display()
                )));
            }
        }
    }
    check_ext4_magic(&header)
}

fn mount_attachment(attachment: &Attachment, targets: &mut Vec<String>) -> io::Result<()> {
    let device = resolve_device(attachment.id)?;
    verify_filesystem_type(&device)?;
    mount::mkdir(&attachment.target, 0o700)?;
    let source = syscall::string(device.to_string_lossy().as_ref())?;
    let target = syscall::string(&attachment.target)?;
    let fstype = syscall::string(&attachment.fstype)?;
    let flags = libc::MS_NODEV
        | if attachment.readonly {
            libc::MS_RDONLY
        } else {
            0
        };
    let data = match attachment.fstype.as_str() {
        "ext4" => Some(c"errors=remount-ro,noinit_itable"),
        _ => None,
    };
    mount::mount(
        Some(source.as_c_str()),
        target.as_c_str(),
        Some(fstype.as_c_str()),
        flags,
        data,
    )?;
    targets.push(attachment.target.clone());
    Ok(())
}

fn unmount(target: &str) -> io::Result<()> {
    let target = syscall::string(target)?;
    syscall::check(
        unsafe { libc::umount(target.as_ptr()) } as _,
        "unmount attachment filesystem",
    )?;
    Ok(())
}

fn flush_and_unmount(target: &str) -> io::Result<()> {
    let directory = std::fs::File::open(target).map_err(|error| {
        io::Error::other(format!("open attachment target {target}: {error}"))
    })?;
    syscall::check(
        unsafe { libc::syncfs(directory.as_raw_fd()) } as _,
        &format!("sync attachment filesystem {target}"),
    )?;
    drop(directory);
    let path = syscall::string(target)?;
    syscall::check(
        unsafe { libc::umount(path.as_ptr()) } as _,
        &format!("unmount attachment filesystem {target}"),
    )?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample() -> Attachment {
        Attachment {
            id: 1,
            role: "upper".into(),
            target: "/gflux-upper".into(),
            kind: "block".into(),
            fstype: "ext4".into(),
            readonly: false,
        }
    }

    #[test]
    fn validates_overlay_attachments() {
        assert!(validate(false, &[]).is_ok());
        assert!(validate(true, &[sample()]).is_ok());
        assert_eq!(
            validate(false, &[sample()]).unwrap_err().to_string(),
            "unexpected attachments without overlay root"
        );
        assert!(validate(true, &[]).is_err());
        let mut extra = sample();
        extra.id = 2;
        assert!(validate(true, &[sample(), extra]).is_err());
        let duplicate = sample();
        assert!(validate(true, &[sample(), duplicate.clone()]).is_err());
        let mut zero = sample();
        zero.id = 0;
        assert!(validate(true, &[zero]).is_err());
    }

    #[test]
    fn rejects_invalid_attachment_fields() {
        let mut wrong_fstype = sample();
        wrong_fstype.fstype = "xfs".into();
        assert_eq!(
            validate(true, &[wrong_fstype]).unwrap_err().to_string(),
            "unsupported attachment fstype"
        );
        let mut readonly = sample();
        readonly.readonly = true;
        assert!(validate(true, &[readonly]).is_err());
        let mut role = sample();
        role.role = "lower".into();
        assert!(validate(true, &[role]).is_err());
        let mut kind = sample();
        kind.kind = "dir".into();
        assert!(validate(true, &[kind]).is_err());
    }

    #[test]
    fn validates_attachment_targets() {
        for target in ["/gflux-upper", "/mnt/upper", "/a-b_c"] {
            assert!(validate_target(target).is_ok(), "{target}");
        }
        for target in [
            "",
            "relative",
            "/",
            "/proc",
            "/proc/self",
            "/sys",
            "/sys/fs",
            "/dev",
            "/dev/sda",
            "/a/../b",
            "/a/./b",
            "/a//b",
            "/a/",
            "/a\0b",
        ] {
            assert!(validate_target(target).is_err(), "{target}");
        }
    }

    #[test]
    fn parses_device_numbers() {
        assert_eq!(parse_dev_numbers("8:16\n").unwrap(), (8, 16));
        assert_eq!(parse_dev_numbers("259:0").unwrap(), (259, 0));
        for text in ["", "8", "8:", ":16", "8:16:1", "a:b", "-1:2"] {
            assert!(parse_dev_numbers(text).is_err(), "{text}");
        }
        assert_eq!(device_name(1), "gfluxblk1");
    }

    #[test]
    fn checks_ext4_superblock_magic() {
        let mut header = [0u8; SUPERBLOCK_READ_BYTES];
        header[EXT4_MAGIC_OFFSET..EXT4_MAGIC_OFFSET + 2].copy_from_slice(&EXT4_MAGIC.to_le_bytes());
        assert!(check_ext4_magic(&header).is_ok());
        header[EXT4_MAGIC_OFFSET] ^= 0xff;
        assert_eq!(
            check_ext4_magic(&header).unwrap_err().to_string(),
            "attachment filesystem type mismatch"
        );
        assert!(check_ext4_magic(&header[..EXT4_MAGIC_OFFSET + 1]).is_err());
    }

    #[test]
    fn resolves_registered_device_from_sysfs() {
        let root = std::env::temp_dir().join(format!(
            "gflux-attachments-{}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&root);
        let sys = root.join("sys/block/gfluxblk1");
        std::fs::create_dir_all(&sys).unwrap();
        std::fs::write(sys.join("dev"), "8:16\n").unwrap();
        let dev = root.join("dev");
        std::fs::create_dir_all(&dev).unwrap();
        assert!(resolve_device_from(&root.join("sys"), &dev, 1).is_err());
        std::fs::write(dev.join("gfluxblk1"), b"").unwrap();
        assert!(
            resolve_device_from(&root.join("sys"), &dev, 1)
                .unwrap_err()
                .to_string()
                .contains("not a block device")
        );
        std::fs::remove_dir_all(&root).unwrap();
    }
}
