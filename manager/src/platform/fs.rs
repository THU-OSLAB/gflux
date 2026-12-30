//! Shared filesystem primitives: crash-atomic writes and inode identity checks.
use std::fs::{self, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

static TEMP_SEQ: AtomicU64 = AtomicU64::new(0);

/// Atomically write `bytes` to `path` with `mode` via a same-directory
/// temporary file (`O_CREAT | O_EXCL | O_NOFOLLOW`), optional `sync_all`, and
/// `rename`. Removes the temporary file on any write, sync, or rename error.
pub(crate) fn atomic_write(path: &Path, mode: u32, bytes: &[u8], sync: bool) -> io::Result<()> {
    let parent = path
        .parent()
        .ok_or_else(|| io::Error::other("atomic_write requires a parent directory"))?;
    let name = path
        .file_name()
        .and_then(|n| n.to_str())
        .ok_or_else(|| io::Error::other("atomic_write requires a UTF-8 file name"))?;
    let pid = std::process::id();
    let (tmp, mut file) = loop {
        let seq = TEMP_SEQ.fetch_add(1, Ordering::Relaxed);
        let tmp = parent.join(format!(".{name}+tmp.{pid}.{seq}"));
        match OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(mode)
            .custom_flags(libc::O_NOFOLLOW)
            .open(&tmp)
        {
            Ok(file) => break (tmp, file),
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(error) => return Err(error),
        }
    };
    let written = file
        .write_all(bytes)
        .and_then(|()| if sync { file.sync_all() } else { Ok(()) });
    drop(file);
    if let Err(error) = written.and_then(|()| fs::rename(&tmp, path)) {
        let _ = fs::remove_file(&tmp);
        return Err(error);
    }
    Ok(())
}

/// Return the `(dev, ino)` pair identifying one filesystem inode.
pub(crate) fn inode_id(meta: &fs::Metadata) -> (u64, u64) {
    (meta.dev(), meta.ino())
}

/// True when two metadata snapshots refer to the same `(dev, ino)`.
pub(crate) fn same_inode(a: &fs::Metadata, b: &fs::Metadata) -> bool {
    inode_id(a) == inode_id(b)
}
