//! Filesystem confinement for the host process.
//!
//! The guest kernel runs in this process and reaches the host through the
//! host call ABI, so every path-based host access is confined here. Landlock
//! allows the inherited export trees and the selected gflux device nodes only; it
//! also rejects mount, move_mount, umount and pivot_root. Descriptors opened
//! before enforcement (console, agent socket, control device) stay usable.
//! The sandbox is installed before any host thread runs guest code.

use gflux_abi::boot::{HostExport, LinuxBoot};
use std::ffi::CString;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

/// Name of the debug switch that runs the host process without Landlock.
const UNCONFINED: &str = "GFLUX_HOST_FS_UNCONFINED";

/* Landlock UAPI from linux/landlock.h. */
const CREATE_RULESET_VERSION: u32 = 1;
const RULE_PATH_BENEATH: u32 = 1;

const FS_EXECUTE: u64 = 1 << 0;
const FS_WRITE_FILE: u64 = 1 << 1;
const FS_READ_FILE: u64 = 1 << 2;
const FS_READ_DIR: u64 = 1 << 3;
const FS_REFER: u64 = 1 << 13;
const FS_TRUNCATE: u64 = 1 << 14;
/* Rights handled by Landlock 5.13: everything through MAKE_SYM. */
const FS_V1: u64 = (1 << 13) - 1;

#[repr(C)]
struct RulesetAttr {
    handled_access_fs: u64,
    handled_access_net: u64,
}

#[repr(C, packed)]
struct PathBeneathAttr {
    allowed_access: u64,
    parent_fd: i32,
}

/// Confine this process to the export trees and gflux device nodes.
///
/// Must run after all host-side setup opens (guest image, control device,
/// diagnostics) and before any host thread enters guest code. On kernels
/// without Landlock this fails unless `GFLUX_HOST_FS_UNCONFINED=1` is set.
pub fn install(config: &LinuxBoot) -> io::Result<()> {
    if std::env::var(UNCONFINED).is_ok_and(|value| value == "1") {
        eprintln!("gflux-host-linux: filesystem confinement disabled by {UNCONFINED}");
        return Ok(());
    }
    /*
     * IOCTL_DEV is left unhandled: it does not affect path confinement, the
     * guest ioctls the gflux device descriptors, and seccomp owns the host
     * ioctl surface.
     */
    let abi = abi_version()?;
    let mut handled = FS_V1;
    if abi >= 2 {
        handled |= FS_REFER;
    }
    if abi >= 3 {
        handled |= FS_TRUNCATE;
    }
    let ruleset = create_ruleset(handled)?;
    for export in &config.exports {
        let access = export_access(export, handled)?;
        add_rule(&ruleset, export.fd, access)
            .map_err(|error| io::Error::other(format!("export {}: {error}", export.tag)))?;
    }
    #[cfg(feature = "detach")]
    let devices = [gflux_abi::linux::detach::DEVICE_PATH];
    #[cfg(not(feature = "detach"))]
    let devices = [
        gflux_abi::linux::abi::DEVICE_PATH,
        gflux_abi::linux::abi::MM_DEVICE_PATH,
    ];
    for path in devices {
        let device =
            open_path(path).map_err(|error| io::Error::other(format!("{path}: {error}")))?;
        add_rule(&ruleset, device.as_raw_fd(), FS_READ_FILE | FS_WRITE_FILE)
            .map_err(|error| io::Error::other(format!("{path}: {error}")))?;
    }
    restrict_self(&ruleset)
}

/// Rights granted to one export: read-only exports get read access, writable
/// exports get the handled access set except execute.
fn export_access(export: &HostExport, handled: u64) -> io::Result<u64> {
    let mut stat: libc::stat = unsafe { std::mem::zeroed() };
    // SAFETY: fstat writes only the provided stat buffer.
    if unsafe { libc::fstat(export.fd, &mut stat) } != 0 {
        return Err(io::Error::last_os_error());
    }
    let directory = (stat.st_mode & libc::S_IFMT) == libc::S_IFDIR;
    let access = match (directory, export.readonly) {
        (true, true) => FS_READ_FILE | FS_READ_DIR,
        (true, false) => handled & !FS_EXECUTE,
        (false, true) => FS_READ_FILE,
        // No host exec is part of the runtime; do not grant FS_EXECUTE.
        (false, false) => FS_READ_FILE | FS_WRITE_FILE | FS_TRUNCATE,
    };
    Ok(access & handled)
}

fn abi_version() -> io::Result<u32> {
    // SAFETY: a version query passes no ruleset attributes.
    let version = unsafe {
        libc::syscall(
            libc::SYS_landlock_create_ruleset,
            std::ptr::null::<RulesetAttr>(),
            0usize,
            CREATE_RULESET_VERSION,
        )
    };
    if version < 1 {
        return Err(landlock_error(io::Error::last_os_error()));
    }
    Ok(version as u32)
}

fn create_ruleset(handled: u64) -> io::Result<OwnedFd> {
    let attr = RulesetAttr {
        handled_access_fs: handled,
        handled_access_net: 0,
    };
    // SAFETY: attr is a valid ruleset description of the size passed.
    let fd = unsafe {
        libc::syscall(
            libc::SYS_landlock_create_ruleset,
            std::ptr::from_ref(&attr),
            std::mem::size_of::<RulesetAttr>(),
            0usize,
        )
    };
    if fd < 0 {
        return Err(landlock_error(io::Error::last_os_error()));
    }
    // SAFETY: a successful landlock_create_ruleset returns an owned fd.
    Ok(unsafe { OwnedFd::from_raw_fd(fd as i32) })
}

fn add_rule(ruleset: &OwnedFd, parent: i32, access: u64) -> io::Result<()> {
    let rule = PathBeneathAttr {
        allowed_access: access,
        parent_fd: parent,
    };
    // SAFETY: rule is a valid path-beneath description of the size the
    // kernel copies, and parent is an open descriptor owned by this process.
    let result = unsafe {
        libc::syscall(
            libc::SYS_landlock_add_rule,
            ruleset.as_raw_fd(),
            RULE_PATH_BENEATH,
            std::ptr::from_ref(&rule),
            0usize,
        )
    };
    if result < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

fn restrict_self(ruleset: &OwnedFd) -> io::Result<()> {
    // SAFETY: prctl with these arguments has no pointer inputs.
    if unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) } != 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: the ruleset fd is live and the flags argument is zero.
    let result = unsafe {
        libc::syscall(
            libc::SYS_landlock_restrict_self,
            ruleset.as_raw_fd(),
            0usize,
        )
    };
    if result < 0 {
        return Err(landlock_error(io::Error::last_os_error()));
    }
    Ok(())
}

fn open_path(path: &str) -> io::Result<OwnedFd> {
    let path = CString::new(path).map_err(io::Error::other)?;
    // SAFETY: path is a valid C string and O_PATH needs no access mode.
    let fd = unsafe { libc::open(path.as_ptr(), libc::O_PATH | libc::O_CLOEXEC) };
    if fd < 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: open returns ownership of a new descriptor.
    Ok(unsafe { OwnedFd::from_raw_fd(fd) })
}

fn landlock_error(error: io::Error) -> io::Error {
    io::Error::new(
        io::ErrorKind::Unsupported,
        format!(
            "Landlock filesystem confinement is unavailable: {error} \
             (set {UNCONFINED}=1 to run unconfined for debugging)"
        ),
    )
}
