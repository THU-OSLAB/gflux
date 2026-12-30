//! Admitted host resources attached to one guest instance generation.
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::unix::fs::{FileTypeExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

use gflux_abi::boot::UPPER_FSTYPE;

use super::{config::Config, invalid};

/// Resolve the optional writable overlay upper block device or image file from
/// OCI annotations.
pub(super) fn requested(config: &Config) -> io::Result<Option<PathBuf>> {
    let annotations = &config.annotations;
    match annotations.get("org.gflux.rootfs").map(String::as_str) {
        None | Some("hostfs") => return Ok(None),
        Some("overlay") if config.root.readonly => return Ok(None),
        Some("overlay") => {}
        Some(mode) => {
            return Err(invalid(format!(
                "org.gflux.rootfs must be hostfs or overlay, got {mode:?}"
            )));
        }
    }
    if annotations.contains_key(super::pod::CONTAINER_TYPE) {
        return Err(invalid("writable overlay requires a standalone container"));
    }
    let raw = annotations
        .get("org.gflux.rootfs.upper")
        .ok_or_else(|| invalid("overlay rootfs requires org.gflux.rootfs.upper"))?;
    if let Some(fstype) = annotations.get("org.gflux.rootfs.fstype")
        && fstype != UPPER_FSTYPE
    {
        return Err(invalid(format!(
            "org.gflux.rootfs.fstype must be {UPPER_FSTYPE}, got {fstype:?}"
        )));
    }
    if !Path::new(raw).is_absolute() {
        return Err(invalid(format!(
            "rootfs upper path must be absolute, got {raw:?}"
        )));
    }
    let source =
        fs::canonicalize(raw).map_err(|error| invalid(format!("rootfs upper {raw}: {error}")))?;
    check_source(&fs::metadata(&source)?)?;
    Ok(Some(source))
}

fn check_source(meta: &fs::Metadata) -> io::Result<()> {
    let kind = meta.file_type();
    if !(kind.is_block_device() || (kind.is_file() && meta.len() > 0)) {
        return Err(invalid(
            "rootfs upper must be a block device or nonempty regular file",
        ));
    }
    Ok(())
}

/// Fix one admitted resource descriptor for this instance generation.
/// Block devices are opened exclusively; regular images are not locked.
pub(crate) fn open(source: &Path) -> io::Result<File> {
    let meta = fs::metadata(source)?;
    check_source(&meta)?;
    let mut flags = libc::O_CLOEXEC | libc::O_NOFOLLOW;
    if meta.file_type().is_block_device() {
        flags |= libc::O_EXCL;
    }
    let file = OpenOptions::new()
        .read(true)
        .write(true)
        .custom_flags(flags)
        .open(source)
        .map_err(|error| {
            io::Error::new(
                error.kind(),
                format!("open rootfs upper {}: {error}", source.display()),
            )
        })?;
    check_source(&file.metadata()?)?;
    Ok(file)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rejects_unsupported_upper_before_opening_the_image() {
        let config = Config::parse(
            br#"{
            "ociVersion":"1.2.0", "root":{"path":"rootfs"},
            "process":{"args":["/init"], "cwd":"/", "user":{"uid":0,"gid":0}},
            "annotations":{"org.gflux.rootfs":"overlay", "org.gflux.rootfs.upper":"/missing",
                           "org.gflux.rootfs.fstype":"xfs"}
        }"#,
        )
        .unwrap();
        let error = requested(&config).unwrap_err().to_string();
        assert!(error.contains("ext4") && error.contains("xfs"), "{error}");
    }
}
