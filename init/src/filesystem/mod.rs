//! Resolve every workload path against the held root; proc magic links never
//! become host authority. Policies preserve restrictions on nested mounts.
mod attachments;
mod dev;
mod mountpoints;
mod mounts;
mod overlay;
mod policy;

use crate::{mount, syscall};
use gflux_abi::boot::control::{HOSTFS_FSTYPE, ROOT_EXPORT, ROOT_MOUNT};
use gflux_abi::launch::{Launch, ROOT_READONLY};
use rustix::fs::{Mode, OFlags, ResolveFlags, open, openat2};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::PathBuf;

pub(crate) use attachments::{finish as finish_upper, prepare as prepare_upper};

pub(super) fn in_root(root: &OwnedFd, path: &str, flags: OFlags) -> io::Result<OwnedFd> {
    let path = syscall::string(path)?;
    Ok(openat2(
        root,
        &path,
        flags | OFlags::CLOEXEC,
        Mode::empty(),
        ResolveFlags::NO_MAGICLINKS | ResolveFlags::IN_ROOT,
    )?)
}

pub(super) fn open_root() -> io::Result<OwnedFd> {
    open(
        ROOT_MOUNT,
        OFlags::PATH | OFlags::DIRECTORY | OFlags::CLOEXEC,
        Mode::empty(),
    )
    .map_err(|error| io::Error::other(format!("root handle: {error}")))
}

pub(super) fn fd_path(fd: &OwnedFd) -> std::ffi::CString {
    syscall::string(&format!("/proc/self/fd/{}", fd.as_raw_fd())).unwrap()
}

pub(super) enum Exports {
    Registered,
    Published(PathBuf),
}

impl Exports {
    fn mount(&self, tag: &str, target: &std::ffi::CStr, flags: u64) -> io::Result<()> {
        match self {
            Self::Registered => {
                if !gflux_abi::agent::valid_id(tag) {
                    return Err(io::Error::other("invalid export identifier"));
                }
                let source = syscall::string(tag)?;
                let fstype = syscall::string(HOSTFS_FSTYPE)?;
                mount::mount(Some(&source), target, Some(&fstype), flags, None)
            }
            Self::Published(root) => crate::member::bind(root, tag, target, flags),
        }
    }
}

/// Assemble the workload root filesystem, OCI mounts, device nodes, and path
/// policies, returning an open descriptor for `config.cwd` inside the new root.
pub fn setup(config: &Launch, member: Option<&str>, upper: Option<&str>) -> io::Result<OwnedFd> {
    let exports = match member {
        Some(id) => Exports::Published(crate::member::exports(id)?),
        None => Exports::Registered,
    };
    mount::mkdir("/proc", 0o555)?;
    mount::mount(
        Some(c"proc"),
        c"/proc",
        Some(c"proc"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )?;
    mount::mkdir(ROOT_MOUNT, 0o700)?;
    // The root honors set-user-ID binaries, as an OCI root filesystem does;
    // noNewPrivileges and the capability sets bound what they gain.
    if let Some(upper) = upper {
        overlay::mount(&exports, upper)?;
    } else {
        let root_target = syscall::string(ROOT_MOUNT)?;
        exports.mount(
            ROOT_EXPORT,
            &root_target,
            libc::MS_NODEV
                | if config.flags & ROOT_READONLY != 0 {
                    libc::MS_RDONLY
                } else {
                    0
                },
        )?;
    }
    let mut root = open_root()?;
    if config.flags & ROOT_READONLY != 0 {
        root = mountpoints::prepare(root, &config.mounts)?;
    }
    mounts::apply(&root, config, &exports)?;
    dev::create_nodes(&root, &config.device_nodes)?;
    if !config.masked_paths.is_empty() {
        // All member mount namespaces share the trusted bootstrap root.
        // Each mask mounts the same empty inode read-only.
        std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create(true)
            .truncate(false)
            .open("/gflux-mask-file")?;
    }
    policy::apply(&root, &config.masked_paths, policy::PathPolicy::Masked)?;
    policy::apply(&root, &config.readonly_paths, policy::PathPolicy::ReadOnly)?;
    mounts::mkdir_tree(&root, &config.cwd)?;
    in_root(&root, &config.cwd, OFlags::PATH | OFlags::DIRECTORY)
}
