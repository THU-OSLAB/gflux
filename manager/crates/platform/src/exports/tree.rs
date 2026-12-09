//! Detached mount trees that carry exports into the Linux host process.
use std::ffi::CStr;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::Command;

const MOUNT_ATTR_RDONLY: u64 = 0x1;
const MOUNT_ATTR_NOSUID: u64 = 0x2;
const MOUNT_ATTR_NODEV: u64 = 0x4;

#[repr(C)]
struct MountAttr {
    set: u64,
    clear: u64,
    propagation: u64,
    userns_fd: u64,
}

/// Clone the mount at `source` into a detached tree and return its root.
///
/// A non-recursive tree hides submounts below the source. A recursive tree
/// carries them into the detached mount namespace. The result is immune to
/// later changes of the caller's mount namespace. Read-only exports are
/// read-only in the host as well, and the host never follows set-user-ID bits
/// or device nodes through an export.
/// Needs CAP_SYS_ADMIN over the caller's mount namespace.
pub fn detach(source: &Path, read_only: bool, recursive: bool) -> io::Result<OwnedFd> {
    let path = std::ffi::CString::new(source.as_os_str().as_encoded_bytes())?;
    let raw = unsafe {
        libc::syscall(
            libc::SYS_open_tree,
            libc::AT_FDCWD,
            path.as_ptr(),
            libc::OPEN_TREE_CLONE
                | libc::OPEN_TREE_CLOEXEC
                | if recursive {
                    libc::AT_RECURSIVE as u32
                } else {
                    0
                },
        )
    };
    if raw < 0 {
        return Err(io::Error::last_os_error());
    }
    // SAFETY: open_tree returns ownership of a new descriptor.
    let tree = unsafe { OwnedFd::from_raw_fd(raw as RawFd) };
    let attributes = MountAttr {
        set: MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | if read_only { MOUNT_ATTR_RDONLY } else { 0 },
        clear: 0,
        propagation: 0,
        userns_fd: 0,
    };
    let empty: &CStr = c"";
    if unsafe {
        libc::syscall(
            libc::SYS_mount_setattr,
            tree.as_raw_fd(),
            empty.as_ptr(),
            (libc::AT_EMPTY_PATH as i32) | if recursive { libc::AT_RECURSIVE } else { 0 },
            &attributes,
            std::mem::size_of::<MountAttr>(),
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(tree)
}

/// Let the host process inherit the export trees under their current numbers.
pub fn install(command: &mut Command, trees: Vec<OwnedFd>) {
    // SAFETY: the child only clears close-on-exec flags before exec; the
    // descriptors stay open in the parent until spawn returns.
    unsafe {
        command.pre_exec(move || {
            for tree in &trees {
                if libc::fcntl(tree.as_raw_fd(), libc::F_SETFD, 0) < 0 {
                    return Err(io::Error::last_os_error());
                }
            }
            Ok(())
        });
    }
}
