//! Bundle GNU libc and loader injection at their ordinary guest paths.
use super::RUNTIME;
use crate::mount;
use crate::syscall::{check, string};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

fn bind_runtime(root: &OwnedFd, source: &str, target: &str) -> io::Result<bool> {
    let fd = match super::in_root(root, target, libc::O_PATH) {
        Err(error) if error.raw_os_error() == Some(libc::ENOENT) => return Ok(false),
        result => result?,
    };
    let mut stat: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(fd.as_raw_fd(), &mut stat) } as _,
        "runtime inode",
    )?;
    if stat.st_mode & libc::S_IFMT != libc::S_IFREG {
        return Err(io::Error::other("runtime target must be a regular file"));
    }
    mount::bind_mount(
        &string(source)?,
        &super::fd_path(&fd),
        libc::MS_RDONLY | libc::MS_NODEV | libc::MS_NOSUID,
    )?;
    Ok(true)
}

pub(super) fn install(root: &OwnedFd) -> io::Result<()> {
    const DIRECTORIES: &[&str] = &[
        "/lib/x86_64-linux-gnu",
        "/usr/lib/x86_64-linux-gnu",
        "/lib64",
        "/usr/lib64",
        "/lib",
        "/usr/lib",
    ];
    let mut libc_installed = false;
    let mut loader_installed = false;
    for entry in std::fs::read_dir(RUNTIME)? {
        let entry = entry?;
        let name = entry
            .file_name()
            .into_string()
            .map_err(|_| io::Error::other("runtime filename is not UTF-8"))?;
        if !name.contains(".so.") {
            continue;
        }
        for directory in DIRECTORIES {
            if bind_runtime(
                root,
                &format!("{RUNTIME}/{name}"),
                &format!("{directory}/{name}"),
            )? {
                libc_installed |= name == "libc.so.6";
                loader_installed |= name.starts_with("ld-linux-");
            }
        }
    }
    if !libc_installed || !loader_installed {
        return Err(io::Error::other(
            "bundle GNU libc/loader targets are missing",
        ));
    }
    Ok(())
}
