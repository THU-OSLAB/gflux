//! Mount table application inside the held root.
use crate::host::Host;
use crate::mount;
use crate::syscall::{self, string};
use gflux_abi::launch::Mount;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

pub(super) fn mkdir_tree(root: &OwnedFd, path: &str) -> io::Result<()> {
    let mut current = String::new();
    for part in path.split('/').filter(|part| !part.is_empty()) {
        let parent = if current.is_empty() { "/" } else { &current };
        let next = format!("{current}/{part}");
        match super::in_root(root, &next, libc::O_PATH | libc::O_DIRECTORY) {
            Ok(_) => {
                current = next;
                continue;
            }
            Err(e) if e.raw_os_error() == Some(libc::ENOENT) => (),
            Err(e) => return Err(e),
        }
        let directory = super::in_root(root, parent, libc::O_PATH | libc::O_DIRECTORY)?;
        let name = string(part)?;
        if unsafe { libc::mkdirat(directory.as_raw_fd(), name.as_ptr(), 0o755) } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
        current.push('/');
        current.push_str(part);
        let _ = super::in_root(root, &current, libc::O_PATH | libc::O_DIRECTORY)?;
    }
    Ok(())
}

fn file_target(root: &OwnedFd, path: &str) -> io::Result<OwnedFd> {
    let fd = match super::in_root(root, path, libc::O_PATH) {
        Ok(fd) => fd,
        Err(e) if e.raw_os_error() == Some(libc::ENOENT) => {
            let (parent, base) = path
                .rsplit_once('/')
                .ok_or_else(|| io::Error::other("invalid file mount target"))?;
            let parent = if parent.is_empty() { "/" } else { parent };
            mkdir_tree(root, parent)?;
            let dir = super::in_root(root, parent, libc::O_PATH | libc::O_DIRECTORY)?;
            let name = string(base)?;
            let new = unsafe {
                libc::openat(
                    dir.as_raw_fd(),
                    name.as_ptr(),
                    libc::O_WRONLY
                        | libc::O_CREAT
                        | libc::O_EXCL
                        | libc::O_NOFOLLOW
                        | libc::O_CLOEXEC,
                    0o644,
                )
            };
            if new >= 0 {
                drop(syscall::fd(new, "create file mountpoint")?);
            } else if io::Error::last_os_error().kind() != io::ErrorKind::AlreadyExists {
                return Err(io::Error::last_os_error());
            }
            super::in_root(root, path, libc::O_PATH)?
        }
        Err(e) => return Err(e),
    };
    let file = std::fs::File::from(fd);
    if !file.metadata()?.is_file() {
        return Err(io::Error::other("expected a regular file mountpoint"));
    }
    Ok(file.into())
}

fn mount_at(root: &OwnedFd, entry: &Mount, transport: Host) -> io::Result<()> {
    if entry.kind == gflux_abi::launch::FILE_EXPORT {
        let target = file_target(root, &entry.target)?;
        return transport.mount_export_node(
            &entry.source,
            &super::fd_path(&target),
            entry.flags,
            true,
        );
    }
    mkdir_tree(root, &entry.target)?;
    let target = super::in_root(root, &entry.target, libc::O_PATH | libc::O_DIRECTORY)?;
    if entry.kind == gflux_abi::launch::EXPORT_FILESYSTEM || entry.kind == "virtiofs" {
        transport.mount_export_node(&entry.source, &super::fd_path(&target), entry.flags, false)?;
    } else {
        let (source, kind, data) = (
            string(&entry.source)?,
            string(&entry.kind)?,
            string(&entry.data)?,
        );
        mount::mount(
            Some(&source),
            &super::fd_path(&target),
            Some(&kind),
            entry.flags,
            (!entry.data.is_empty()).then_some(&*data),
        )?;
    }
    Ok(())
}

/// Mount every OCI mount in order and install /dev nodes when the workload
/// mounted its own device tmpfs.
pub(super) fn apply(
    root: &OwnedFd,
    config: &gflux_abi::launch::Launch,
    host: Host,
) -> io::Result<()> {
    for entry in &config.mounts {
        mount_at(root, entry, host)
            .map_err(|error| io::Error::other(format!("mount {}: {error}", entry.target)))?;
        if entry.target == "/dev" && entry.kind == "tmpfs" {
            super::dev::setup(root)
                .map_err(|error| io::Error::other(format!("populate /dev: {error}")))?;
        }
    }
    Ok(())
}
