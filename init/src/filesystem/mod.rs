//! Resolve every workload path against the held root; proc magic links never
//! become host authority. Policies preserve restrictions on nested mounts.
mod attachments;
mod dev;
mod mountpoints;
mod mounts;
mod overlay;
mod policy;

use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

use gflux_abi::launch::{Launch, ROOT_READONLY};

use crate::host::Host;
use crate::mount;
use crate::syscall;

pub(crate) use attachments::{finish as finish_attachments, prepare as prepare_attachments};

pub const ROOT: &str = "/gflux-root";

#[repr(C)]
struct OpenHow {
    flags: u64,
    mode: u64,
    resolve: u64,
}

pub(super) fn in_root(root: &OwnedFd, path: &str, flags: i32) -> io::Result<OwnedFd> {
    let how = OpenHow {
        flags: (flags | libc::O_CLOEXEC) as _,
        mode: 0,
        resolve: 0x10 | 0x02,
    };
    let path = syscall::string(path)?;
    let raw = unsafe {
        libc::syscall(
            libc::SYS_openat2,
            root.as_raw_fd(),
            path.as_ptr(),
            &how,
            std::mem::size_of::<OpenHow>(),
        )
    };
    // Keep the original errno for optional absent paths.
    if raw < 0 {
        return Err(io::Error::last_os_error());
    }
    syscall::fd(raw as i32, "open root path")
}

pub(super) fn open_root() -> io::Result<OwnedFd> {
    syscall::fd(
        unsafe {
            libc::open(
                c"/gflux-root".as_ptr(),
                libc::O_PATH | libc::O_DIRECTORY | libc::O_CLOEXEC,
            )
        },
        "root handle",
    )
}

pub(super) fn fd_path(fd: &OwnedFd) -> std::ffi::CString {
    syscall::string(&format!("/proc/self/fd/{}", fd.as_raw_fd())).unwrap()
}

pub(super) enum Exports {
    Registered(Host),
    Published(PathBuf),
}

use std::path::PathBuf;
impl Exports {
    fn mount(&self, tag: &str, target: &std::ffi::CStr, flags: u64, file: bool) -> io::Result<()> {
        match self {
            Self::Registered(host) => host.mount_export_node(tag, target, flags, file),
            Self::Published(root) => crate::member::bind(root, tag, target, flags),
        }
    }
}
pub fn setup(config: &Launch, host: Host, member: Option<&str>) -> io::Result<OwnedFd> {
    let exports = match member {
        Some(id) => Exports::Published(crate::member::exports(id)?),
        None => Exports::Registered(host),
    };
    mount::mkdir("/proc", 0o555)?;
    mount::mount(
        Some(c"proc"),
        c"/proc",
        Some(c"proc"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )?;
    mount::mkdir(ROOT, 0o700)?;
    // The root honors set-user-ID binaries, as an OCI root filesystem does;
    // noNewPrivileges and the capability sets bound what they gain.
    if config.flags & gflux_abi::launch::ROOT_OVERLAY != 0 {
        overlay::mount(&exports)?;
    } else {
        exports.mount(
            "gflux-root",
            c"/gflux-root",
            libc::MS_NODEV
                | if config.flags & ROOT_READONLY != 0 {
                    libc::MS_RDONLY
                } else {
                    0
                },
            false,
        )?;
    }
    let mut root = open_root()?;
    if host == Host::Linux && config.flags & ROOT_READONLY != 0 {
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
    policy::apply(&root, &config.masked_paths, true)?;
    policy::apply(&root, &config.readonly_paths, false)?;
    mounts::mkdir_tree(&root, &config.cwd)?;
    in_root(&root, &config.cwd, libc::O_PATH | libc::O_DIRECTORY)
}
