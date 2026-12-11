//! Admitted host resources attached to one guest instance generation.
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::unix::fs::{FileTypeExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

use super::{config::Config, invalid};

pub(crate) const ROLE_UPPER: &str = "upper";
pub(crate) const TARGET_UPPER: &str = "/gflux-upper";

pub(crate) struct AttachmentRequest {
    pub(crate) source: PathBuf,
    pub(crate) fstype: String,
}

pub(super) fn requested(config: &Config, uos: bool) -> io::Result<Option<AttachmentRequest>> {
    let standalone = !uos
        && !config
            .annotations
            .contains_key("io.kubernetes.cri.container-type");
    let Some(mode) = config.annotations.get("org.gflux.rootfs") else {
        return Ok(None);
    };
    match mode.as_str() {
        "hostfs" => return Ok(None),
        "overlay" if config.root.readonly => return Ok(None),
        "overlay" if standalone => {}
        "overlay" => {
            return Err(invalid(
                "writable overlay requires a standalone Linux container",
            ));
        }
        _ => return Err(invalid("rootfs must be hostfs or overlay")),
    }
    let raw = config
        .annotations
        .get("org.gflux.rootfs.upper")
        .ok_or_else(|| invalid("overlay rootfs requires org.gflux.rootfs.upper"))?;
    let fstype = config
        .annotations
        .get("org.gflux.rootfs.fstype")
        .map(String::as_str)
        .unwrap_or("ext4");
    if fstype.is_empty()
        || fstype.len() > 16
        || !fstype
            .bytes()
            .all(|byte| byte.is_ascii_alphanumeric() || byte == b'_')
    {
        return Err(invalid(
            "rootfs upper fstype must be 1 to 16 ASCII alphanumeric or '_' bytes",
        ));
    }
    let source = admit_source(Path::new(raw))?;
    Ok(Some(AttachmentRequest {
        source,
        fstype: fstype.to_owned(),
    }))
}

fn admit_source(raw: &Path) -> io::Result<PathBuf> {
    if !raw.is_absolute() {
        return Err(invalid("rootfs upper path must be absolute"));
    }
    let source = fs::canonicalize(raw)
        .map_err(|error| invalid(format!("rootfs upper {}: {error}", raw.display())))?;
    let meta = fs::metadata(&source)
        .map_err(|error| invalid(format!("rootfs upper {}: {error}", source.display())))?;
    let kind = meta.file_type();
    if !(kind.is_block_device() || (kind.is_file() && meta.len() > 0)) {
        return Err(invalid(
            "rootfs upper must be a block device or nonempty regular file",
        ));
    }
    Ok(source)
}

/// Fix one admitted resource descriptor for this instance generation.
/// Block devices are opened exclusively; regular images are not locked.
pub(crate) fn open(source: &Path) -> io::Result<File> {
    let source = admit_source(source)?;
    let meta = fs::metadata(&source)?;
    let mut flags = libc::O_CLOEXEC | libc::O_NOFOLLOW;
    if meta.file_type().is_block_device() {
        flags |= libc::O_EXCL;
    }
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .custom_flags(flags)
        .open(&source)
        .map_err(|error| {
            io::Error::new(
                error.kind(),
                format!("open rootfs upper {}: {error}", source.display()),
            )
        })?;
    let meta = file.metadata()?;
    let kind = meta.file_type();
    if !(kind.is_block_device() || (kind.is_file() && meta.len() > 0)) {
        return Err(invalid(
            "rootfs upper must be a block device or nonempty regular file",
        ));
    }
    Ok(file)
}
