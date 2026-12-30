//! Mount the single writable overlay layer in the parent's namespace.
//! The child inherits the mount and the parent flushes it after workload exit.
use crate::{control, mount, syscall};
use gflux_abi::boot::{Attachment, UPPER_FSTYPE};
use std::fs::{File, OpenOptions, read_to_string};
use std::io;
use std::os::unix::fs::{FileExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

const EXT4_MAGIC: u16 = 0xef53;
const EXT4_MAGIC_OFFSET: usize = 1024 + 56;
const SUPERBLOCK_READ_BYTES: usize = 2048;

/// Mount the validated upper before fork. Keep the target for final syncfs.
pub(crate) fn prepare(overlay: bool) -> io::Result<Option<String>> {
    let attachments = control::attachments()?;
    let Some(upper) = validate(overlay, &attachments)? else {
        return Ok(None);
    };
    let device = resolve_device(Path::new("/sys"), Path::new("/dev"), upper.id)?;
    verify_filesystem_type(&device)?;
    mount::mkdir(&upper.target, 0o700)?;
    let source = syscall::string(device.to_string_lossy().as_ref())?;
    let target = syscall::string(&upper.target)?;
    let fstype = syscall::string(&upper.fstype)?;
    mount::mount(
        Some(&source),
        &target,
        Some(&fstype),
        libc::MS_NODEV,
        Some(c"errors=remount-ro,noinit_itable"),
    )?;
    Ok(Some(upper.target.clone()))
}

fn validate(overlay: bool, attachments: &[Attachment]) -> io::Result<Option<&Attachment>> {
    let upper = match (overlay, attachments) {
        (false, []) => return Ok(None),
        (false, _) => {
            return Err(io::Error::other(
                "unexpected attachments without overlay root",
            ));
        }
        (true, [upper]) => upper,
        (true, _) => {
            return Err(io::Error::other(format!(
                "overlay root requires one upper attachment, got {}",
                attachments.len()
            )));
        }
    };
    if upper.id == 0 {
        return Err(io::Error::other("upper attachment ID must be positive"));
    }
    if upper.role != "upper" || upper.kind != "block" {
        return Err(io::Error::other(format!(
            "expected a block attachment with role upper, got kind {:?} and role {:?}",
            upper.kind, upper.role
        )));
    }
    if upper.fstype != UPPER_FSTYPE {
        return Err(io::Error::other(format!(
            "upper attachment requires {UPPER_FSTYPE}, got {:?}",
            upper.fstype
        )));
    }
    if upper.readonly {
        return Err(io::Error::other("upper attachment must be writable"));
    }
    validate_target(&upper.target)?;
    Ok(Some(upper))
}

fn validate_target(target: &str) -> io::Result<()> {
    let invalid = || io::Error::other(format!("invalid attachment target: {target}"));
    if !target.starts_with('/') || target == "/" || target.contains('\0') {
        return Err(invalid());
    }
    for (index, component) in target[1..].split('/').enumerate() {
        if matches!(component, "" | "." | "..")
            || (index == 0 && matches!(component, "proc" | "sys" | "dev"))
        {
            return Err(invalid());
        }
    }
    Ok(())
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

fn resolve_device(sys_root: &Path, dev_root: &Path, id: u32) -> io::Result<PathBuf> {
    let name = format!("gfluxblk{id}");
    let sysfs = sys_root.join("block").join(&name).join("dev");
    let text = read_to_string(&sysfs).map_err(|error| {
        io::Error::other(format!(
            "read attachment device {}: {error}",
            sysfs.display()
        ))
    })?;
    let (major, minor) = parse_dev_numbers(&text)
        .map_err(|error| io::Error::other(format!("attachment device {name}: {error}")))?;
    let device = dev_root.join(&name);
    let path = syscall::string(device.to_string_lossy().as_ref())?;
    let status = rustix::fs::stat(&path).map_err(|error| {
        io::Error::other(format!(
            "stat attachment device {}: {error}",
            device.display()
        ))
    })?;
    if status.st_mode & libc::S_IFMT != libc::S_IFBLK {
        return Err(io::Error::other(format!(
            "attachment device {} is not a block device",
            device.display()
        )));
    }
    if status.st_rdev != rustix::fs::makedev(major, minor) {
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
    file.read_exact_at(&mut header, 0).map_err(|error| {
        io::Error::other(format!(
            "read attachment device {}: {error}",
            device.display()
        ))
    })?;
    check_ext4_magic(&header)
}

/// Sync and unmount the writable upper layer after the workload and exec agent
/// have released their root mounts.
pub(crate) fn finish(target: &str) -> io::Result<()> {
    let directory = File::open(target)
        .map_err(|error| io::Error::other(format!("open attachment target {target}: {error}")))?;
    rustix::fs::syncfs(&directory).map_err(|error| {
        io::Error::other(format!("sync attachment filesystem {target}: {error}"))
    })?;
    drop(directory);
    rustix::mount::unmount(target, rustix::mount::UnmountFlags::empty()).map_err(|error| {
        io::Error::other(format!("unmount attachment filesystem {target}: {error}"))
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use gflux_abi::boot::control::UPPER_MOUNT;
    use std::fs;

    fn sample() -> Attachment {
        Attachment {
            id: 1,
            role: "upper".into(),
            target: UPPER_MOUNT.into(),
            kind: "block".into(),
            fstype: UPPER_FSTYPE.into(),
            readonly: false,
        }
    }

    #[test]
    fn validates_overlay_attachments() {
        assert_eq!(validate(false, &[]).unwrap(), None);
        let upper = sample();
        assert_eq!(
            validate(true, std::slice::from_ref(&upper)).unwrap(),
            Some(&upper)
        );
        assert_eq!(
            validate(false, &[sample()]).unwrap_err().to_string(),
            "unexpected attachments without overlay root"
        );
        assert!(validate(true, &[]).is_err());
        let mut extra = sample();
        extra.id = 2;
        assert!(validate(true, &[sample(), extra]).is_err());
        assert!(validate(true, &[sample(), sample()]).is_err());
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
            "upper attachment requires ext4, got \"xfs\""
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
        for target in [UPPER_MOUNT, "/mnt/upper", "/a-b_c"] {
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
        let root = std::env::temp_dir().join(format!("gflux-attachments-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let sys = root.join("sys/block/gfluxblk1");
        fs::create_dir_all(&sys).unwrap();
        fs::write(sys.join("dev"), "8:16\n").unwrap();
        let dev = root.join("dev");
        fs::create_dir_all(&dev).unwrap();
        assert!(resolve_device(&root.join("sys"), &dev, 1).is_err());
        fs::write(dev.join("gfluxblk1"), b"").unwrap();
        assert!(
            resolve_device(&root.join("sys"), &dev, 1)
                .unwrap_err()
                .to_string()
                .contains("not a block device")
        );
        fs::remove_dir_all(&root).unwrap();
    }
}
