//! Private single-file exports for the Linux guest-kernel backend.
use std::ffi::CString;
use std::fs::{self, File, OpenOptions};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::Command;

pub struct FileExport {
    mount: File,
    destination: CString,
}

impl FileExport {
    /// Pin the exact source inode and prepare a directory containing one mountpoint.
    pub fn prepare(source: &Path, directory: &Path) -> io::Result<Self> {
        let source = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_PATH | libc::O_NOFOLLOW)
            .open(source)?;
        if !source.metadata()?.is_file() {
            return Err(io::Error::other("bind source must remain a regular file"));
        }
        let raw = unsafe {
            libc::syscall(
                libc::SYS_open_tree,
                source.as_raw_fd(),
                c"".as_ptr(),
                libc::AT_EMPTY_PATH | libc::OPEN_TREE_CLONE as i32 | libc::O_CLOEXEC,
            )
        };
        if raw < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: open_tree returns ownership of a detached mount descriptor.
        let mount = unsafe { File::from_raw_fd(raw as i32) };
        fs::DirBuilder::new().mode(0o700).create(directory)?;
        let target = directory.join("file");
        OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&target)?;
        Ok(Self {
            mount,
            destination: CString::new(target.as_os_str().as_encoded_bytes())?,
        })
    }

    /// Publish detached mounts only in the new backend's mount namespace.
    pub fn install(command: &mut Command, exports: Vec<Self>) {
        if exports.is_empty() {
            return;
        }
        // SAFETY: paths and mount fds were prepared before fork. The child
        // performs only Linux syscalls before exec; descriptors are CLOEXEC.
        unsafe {
            command.pre_exec(move || {
                if libc::unshare(libc::CLONE_NEWNS) < 0
                    || libc::mount(
                        std::ptr::null(),
                        c"/".as_ptr(),
                        std::ptr::null(),
                        libc::MS_REC | libc::MS_PRIVATE,
                        std::ptr::null(),
                    ) < 0
                {
                    return Err(io::Error::last_os_error());
                }
                for file in &exports {
                    if libc::syscall(
                        libc::SYS_move_mount,
                        file.mount.as_raw_fd(),
                        c"".as_ptr(),
                        libc::AT_FDCWD,
                        file.destination.as_ptr(),
                        libc::MOVE_MOUNT_F_EMPTY_PATH,
                    ) < 0
                    {
                        return Err(io::Error::last_os_error());
                    }
                }
                Ok(())
            });
        }
    }
}
