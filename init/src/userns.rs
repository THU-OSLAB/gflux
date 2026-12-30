//! Create a detached Linux user namespace for setns or mount_setattr.
use std::fs::{self, File};
use std::io::{self, Read};
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixStream;

/// The caller must have authority to install both maps in its parent namespace.
/// The returned descriptor pins the mapped namespace after the helper exits.
pub(crate) fn create(uid: &str, gid: &str) -> io::Result<File> {
    let (mut parent, child) = UnixStream::pair()?;
    let fd = child.as_raw_fd();
    // SAFETY: the child only uses raw system calls before _exit.
    let pid = unsafe { libc::fork() };
    if pid < 0 {
        return Err(io::Error::last_os_error());
    }
    if pid == 0 {
        // SAFETY: post-fork child invokes only async-signal-safe raw syscalls
        // on its own descriptors and stack buffers before _exit.
        unsafe {
            libc::close(parent.as_raw_fd());
            let result = if libc::unshare(libc::CLONE_NEWUSER) == 0 {
                0
            } else {
                *libc::__errno_location()
            };
            let bytes = result.to_ne_bytes();
            if libc::write(fd, bytes.as_ptr().cast(), bytes.len()) == bytes.len() as isize {
                let mut byte = 0u8;
                libc::read(fd, (&raw mut byte).cast(), 1);
            }
            libc::_exit(0)
        }
    }
    drop(child);
    let result = (|| {
        let mut bytes = [0; 4];
        parent.read_exact(&mut bytes)?;
        let errno = i32::from_ne_bytes(bytes);
        if errno != 0 {
            return Err(io::Error::from_raw_os_error(errno));
        }
        fs::write(format!("/proc/{pid}/uid_map"), uid)?;
        fs::write(format!("/proc/{pid}/gid_map"), gid)?;
        File::open(format!("/proc/{pid}/ns/user"))
    })();
    drop(parent);
    // SAFETY: `pid` is the live helper child forked above and a null status pointer discards its status.
    while unsafe { libc::waitpid(pid, std::ptr::null_mut(), 0) } < 0 {
        let e = io::Error::last_os_error();
        if e.kind() != io::ErrorKind::Interrupted {
            return Err(e);
        }
    }
    result
}
