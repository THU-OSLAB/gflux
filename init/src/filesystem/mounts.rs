//! Mount table application inside the held root.
use super::Exports;
use crate::mount;
use crate::syscall::string;
use gflux_abi::launch::Mount;
use rustix::fs::{Mode, OFlags, mkdirat, openat};
use rustix::io::Errno;
use std::io;
use std::os::fd::OwnedFd;

pub(super) fn mkdir_tree(root: &OwnedFd, path: &str) -> io::Result<()> {
    let mut current = String::new();
    for part in path.split('/').filter(|part| !part.is_empty()) {
        let parent = if current.is_empty() { "/" } else { &current };
        let next = format!("{current}/{part}");
        match super::in_root(root, &next, OFlags::PATH | OFlags::DIRECTORY) {
            Ok(_) => {
                current = next;
                continue;
            }
            Err(e) if e.raw_os_error() == Some(libc::ENOENT) => (),
            Err(e) => return Err(e),
        }
        let directory = super::in_root(root, parent, OFlags::PATH | OFlags::DIRECTORY)?;
        let name = string(part)?;
        match mkdirat(&directory, &name, Mode::from_bits_retain(0o755)) {
            Ok(()) | Err(Errno::EXIST) => {}
            Err(error) => return Err(error.into()),
        }
        current.push('/');
        current.push_str(part);
        let _ = super::in_root(root, &current, OFlags::PATH | OFlags::DIRECTORY)?;
    }
    Ok(())
}

fn file_target(root: &OwnedFd, path: &str) -> io::Result<OwnedFd> {
    let fd = match super::in_root(root, path, OFlags::PATH) {
        Ok(fd) => fd,
        Err(e) if e.raw_os_error() == Some(libc::ENOENT) => {
            let (parent, base) = path
                .rsplit_once('/')
                .ok_or_else(|| io::Error::other("invalid file mount target"))?;
            let parent = if parent.is_empty() { "/" } else { parent };
            mkdir_tree(root, parent)?;
            let dir = super::in_root(root, parent, OFlags::PATH | OFlags::DIRECTORY)?;
            let name = string(base)?;
            match openat(
                &dir,
                &name,
                OFlags::WRONLY | OFlags::CREATE | OFlags::EXCL | OFlags::NOFOLLOW | OFlags::CLOEXEC,
                Mode::from_bits_retain(0o644),
            ) {
                Ok(new) => drop(new),
                Err(Errno::EXIST) => {}
                Err(error) => return Err(error.into()),
            }
            super::in_root(root, path, OFlags::PATH)?
        }
        Err(e) => return Err(e),
    };
    let file = std::fs::File::from(fd);
    if !file.metadata()?.is_file() {
        return Err(io::Error::other("expected a regular file mountpoint"));
    }
    Ok(file.into())
}

fn bind(transport: &Exports, entry: &Mount, target: &OwnedFd) -> io::Result<()> {
    use rustix::fs::CWD;
    use rustix::mount::{
        MountAttrFlags, MoveMountFlags, OpenTreeFlags, UnmountFlags, move_mount, open_tree, unmount,
    };
    let dest = super::fd_path(target);
    let Some(map) = &entry.idmap else {
        return transport.mount(&entry.source, &dest, entry.flags);
    };
    // ID maps can only be installed on detached mounts. Keep the original
    // export outside the application root while cloning it.
    let ns = crate::userns::create(&map.uid, &map.gid)?;
    let source = if entry.kind == gflux_abi::launch::FILE_EXPORT {
        std::fs::OpenOptions::new()
            .create(true)
            .write(true)
            .truncate(false)
            .open("/gflux-map-file")?;
        c"/gflux-map-file"
    } else {
        mount::mkdir("/gflux-map-dir", 0o700)?;
        c"/gflux-map-dir"
    };
    transport.mount(&entry.source, source, entry.flags)?;
    let mut flags = OpenTreeFlags::OPEN_TREE_CLONE | OpenTreeFlags::OPEN_TREE_CLOEXEC;
    if map.recursive {
        flags |= OpenTreeFlags::AT_RECURSIVE;
    }
    let tree = open_tree(CWD, source, flags)?;
    unmount(source, UnmountFlags::DETACH)?;
    mount::set_attributes(
        &tree,
        MountAttrFlags::empty(),
        MountAttrFlags::empty(),
        map.recursive,
        Some(&ns),
    )?;
    move_mount(
        &tree,
        c"",
        CWD,
        &dest,
        MoveMountFlags::MOVE_MOUNT_F_EMPTY_PATH | MoveMountFlags::MOVE_MOUNT_T_SYMLINKS,
    )?;
    Ok(())
}

fn mount_at(root: &OwnedFd, entry: &Mount, transport: &Exports) -> io::Result<()> {
    if entry.kind == gflux_abi::launch::FILE_EXPORT {
        let target = file_target(root, &entry.target)?;
        return bind(transport, entry, &target);
    }
    mkdir_tree(root, &entry.target)?;
    let target = super::in_root(root, &entry.target, OFlags::PATH | OFlags::DIRECTORY)?;
    if entry.kind == gflux_abi::launch::EXPORT_FILESYSTEM {
        bind(transport, entry, &target)?;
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
    host: &Exports,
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
