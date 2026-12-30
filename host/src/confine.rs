//! Filesystem confinement for the host process.
//!
//! The guest kernel runs in this process and reaches the host through the
//! host call ABI, so every path-based host access is confined here. Landlock
//! allows only the inherited export trees and rejects mount, move_mount,
//! umount and pivot_root. Descriptors opened
//! before enforcement (console, agent socket, control device) stay usable.
//! The sandbox is installed before any host thread runs guest code.

use crate::runtime::FS_UNCONFINED_ENV as UNCONFINED;
use gflux_abi::boot::{HostExport, LinuxBoot};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

/* Landlock UAPI from linux/landlock.h. */
const CREATE_RULESET_VERSION: u32 = 1;
const RULE_PATH_BENEATH: u32 = 1;

const FS_EXECUTE: u64 = 1 << 0;
const FS_WRITE_FILE: u64 = 1 << 1;
const FS_READ_FILE: u64 = 1 << 2;
const FS_READ_DIR: u64 = 1 << 3;
const FS_MAKE_CHAR: u64 = 1 << 6;
const FS_MAKE_BLOCK: u64 = 1 << 11;
const FS_REFER: u64 = 1 << 13;
const FS_TRUNCATE: u64 = 1 << 14;
const FS_IOCTL_DEV: u64 = 1 << 15;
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

/// Retain only capabilities used for hostfs and the optional packet backend.
/// Apply before creating any guest threads or asynchronous I/O workers.
fn limit_capabilities(packet_network: bool) -> io::Result<()> {
    use linux_raw_sys::general as linux;
    let mut header = linux::__user_cap_header_struct {
        version: linux::_LINUX_CAPABILITY_VERSION_3,
        pid: 0,
    };
    let mut data = [linux::__user_cap_data_struct {
        effective: 0,
        permitted: 0,
        inheritable: 0,
    }; 2];
    // SAFETY: v3 uses two 32-bit capability words for the calling thread.
    if unsafe { libc::syscall(libc::SYS_capget, &mut header, data.as_mut_ptr()) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let mut keep = (1 << linux::CAP_CHOWN)
        | (1 << linux::CAP_DAC_OVERRIDE)
        | (1 << linux::CAP_FOWNER)
        | (1 << linux::CAP_FSETID);
    if packet_network {
        keep |= 1 << linux::CAP_NET_RAW;
    }
    for (word, mask) in data.iter_mut().zip([keep, 0]) {
        word.effective &= mask;
        word.permitted &= mask;
        word.inheritable = 0;
    }
    // SAFETY: same v3 layout as capget. No capability is added.
    if unsafe { libc::syscall(libc::SYS_capset, &header, data.as_ptr()) } < 0 {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}

/// Reduce host privileges and confine future path lookups to the export trees.
///
/// Must run after all host-side setup opens (guest image, control device,
/// diagnostics) and before any host thread enters guest code. When `filesystem`
/// is true, kernels without Landlock return an error.
pub(crate) fn install(config: &LinuxBoot, filesystem: bool) -> io::Result<()> {
    limit_capabilities(config.packet_network)?;
    if !filesystem {
        eprintln!("gflux-host-linux: filesystem confinement disabled by {UNCONFINED}");
        return Ok(());
    }
    let abi = abi_version()?;
    let mut handled = FS_V1;
    if abi >= 2 {
        handled |= FS_REFER;
    }
    if abi >= 3 {
        handled |= FS_TRUNCATE;
    }
    // ABI 5 can deny device ioctls on newly opened files. The pre-opened
    // control device and inherited console handles keep their existing rights.
    if abi >= 5 {
        handled |= FS_IOCTL_DEV;
    }
    let ruleset = create_ruleset(handled)?;
    for export in &config.exports {
        let access = export_access(export, handled)?;
        add_rule(&ruleset, export.fd, access)
            .map_err(|error| io::Error::other(format!("export {}: {error}", export.tag)))?;
    }
    restrict_self(&ruleset)
}

/// Rights granted to one export: read-only exports get read access, writable
/// exports never grant execute, device creation or device ioctl rights.
fn export_access(export: &HostExport, handled: u64) -> io::Result<u64> {
    let mut stat = std::mem::MaybeUninit::<libc::stat>::uninit();
    // SAFETY: `stat` points to writable uninitialized memory of size `libc::stat`.
    if unsafe { libc::fstat(export.fd, stat.as_mut_ptr()) } != 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: `fstat` succeeded and initialized the full `libc::stat` struct.
    let stat = unsafe { stat.assume_init() };
    let directory = (stat.st_mode & libc::S_IFMT) == libc::S_IFDIR;
    let access = match (directory, export.readonly) {
        (true, true) => FS_READ_FILE | FS_READ_DIR,
        // Device nodes belong to the guest's /dev, not the host's backing
        // store. Keep these rights handled but grant them to no directory.
        (true, false) => handled & !(FS_EXECUTE | FS_MAKE_CHAR | FS_MAKE_BLOCK),
        (false, true) => FS_READ_FILE,
        // No host exec is part of the runtime; do not grant FS_EXECUTE.
        (false, false) => FS_READ_FILE | FS_WRITE_FILE | FS_TRUNCATE,
    };
    Ok(access & handled & !FS_IOCTL_DEV)
}

fn abi_version() -> io::Result<u32> {
    // SAFETY: a version query passes a null attr and size 0.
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
    // SAFETY: attr matches the repr(C) UAPI layout and size.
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
    // SAFETY: fd is the new descriptor returned by landlock_create_ruleset.
    Ok(unsafe { OwnedFd::from_raw_fd(fd as i32) })
}

fn add_rule(ruleset: &OwnedFd, parent: i32, access: u64) -> io::Result<()> {
    let rule = PathBeneathAttr {
        allowed_access: access,
        parent_fd: parent,
    };
    // SAFETY: rule is packed UAPI layout; ruleset and parent are live descriptors.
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
    // SAFETY: prctl here takes only scalar arguments.
    if unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) } != 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: ruleset is a live owned descriptor and flags is zero.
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

fn landlock_error(error: io::Error) -> io::Error {
    io::Error::new(
        io::ErrorKind::Unsupported,
        format!(
            "Landlock filesystem confinement is unavailable: {error} \
             (set {UNCONFINED}=1 to run unconfined for debugging)"
        ),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs::File;

    #[test]
    fn writable_trees_never_grant_device_creation() {
        let root = File::open(".").unwrap();
        let mut export = HostExport {
            tag: "root".into(),
            fd: root.as_raw_fd(),
            target: None,
            readonly: false,
            shared: false,
        };
        for handled in [FS_V1, FS_V1 | FS_REFER | FS_TRUNCATE | FS_IOCTL_DEV] {
            let granted = export_access(&export, handled).unwrap();
            assert_eq!(
                granted & (FS_MAKE_BLOCK | FS_MAKE_CHAR | FS_IOCTL_DEV | FS_EXECUTE),
                0
            );
            assert_eq!(granted & FS_WRITE_FILE, FS_WRITE_FILE);
        }
        export.readonly = true;
        assert_eq!(
            export_access(&export, FS_V1).unwrap(),
            FS_READ_FILE | FS_READ_DIR
        );
    }
}
