//! Detached mount trees that carry exports into the Linux host process.
use std::ffi::{CStr, CString};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::Path;

use rustix::fs::CWD;
use rustix::mount::{OpenTreeFlags, open_tree};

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
    let path = CString::new(source.as_os_str().as_encoded_bytes())?;
    let flags = OpenTreeFlags::OPEN_TREE_CLONE
        | OpenTreeFlags::OPEN_TREE_CLOEXEC
        | if recursive {
            OpenTreeFlags::AT_RECURSIVE
        } else {
            OpenTreeFlags::empty()
        };
    let tree = open_tree(CWD, path.as_c_str(), flags)?;
    let attributes = MountAttr {
        set: MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | if read_only { MOUNT_ATTR_RDONLY } else { 0 },
        clear: 0,
        propagation: 0,
        userns_fd: 0,
    };
    let empty: &CStr = c"";
    // SAFETY: `attributes` is a complete `mount_attr` with the kernel's C
    // layout, the empty path addresses the detached tree root, and the syscall
    // only reads the structure during this call.
    if unsafe {
        libc::syscall(
            libc::SYS_mount_setattr,
            tree.as_raw_fd(),
            empty.as_ptr(),
            libc::AT_EMPTY_PATH | if recursive { libc::AT_RECURSIVE } else { 0 },
            &attributes,
            std::mem::size_of::<MountAttr>(),
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    Ok(tree)
}
