//! Resolve every workload path against the held root; proc magic links never
//! become host authority. Policies preserve restrictions on nested mounts.
use crate::{
    Transport,
    sys::{self, MountAttr, check, string},
};
use gflux_abi::launch::{IMMUTABLE_EXEC, Launch, Mount, ROOT_READONLY};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

pub const ROOT: &str = "/gflux-root";
pub const RUNTIME: &str = "/gflux-runtime";

#[repr(C)]
struct OpenHow {
    flags: u64,
    mode: u64,
    resolve: u64,
}

fn in_root(root: &OwnedFd, path: &str, flags: i32) -> io::Result<OwnedFd> {
    let how = OpenHow {
        flags: (flags | libc::O_CLOEXEC) as _,
        mode: 0,
        resolve: 0x10 | 0x02,
    };
    let path = string(path)?;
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
    sys::fd(raw as i32, "open root path")
}

fn open_root() -> io::Result<OwnedFd> {
    sys::fd(
        unsafe {
            libc::open(
                c"/gflux-root".as_ptr(),
                libc::O_PATH | libc::O_DIRECTORY | libc::O_CLOEXEC,
            )
        },
        "root handle",
    )
}

fn fd_path(fd: &OwnedFd) -> std::ffi::CString {
    string(&format!("/proc/self/fd/{}", fd.as_raw_fd())).unwrap()
}

fn mkdir_tree(root: &OwnedFd, path: &str) -> io::Result<()> {
    let mut current = String::new();
    for part in path.split('/').filter(|part| !part.is_empty()) {
        let parent = if current.is_empty() { "/" } else { &current };
        let next = format!("{current}/{part}");
        match in_root(root, &next, libc::O_PATH | libc::O_DIRECTORY) {
            Ok(_) => {
                current = next;
                continue;
            }
            Err(e) if e.raw_os_error() == Some(libc::ENOENT) => (),
            Err(e) => return Err(e),
        }
        let directory = in_root(root, parent, libc::O_PATH | libc::O_DIRECTORY)?;
        let name = string(part)?;
        if unsafe { libc::mkdirat(directory.as_raw_fd(), name.as_ptr(), 0o755) } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
        current.push('/');
        current.push_str(part);
        let _ = in_root(root, &current, libc::O_PATH | libc::O_DIRECTORY)?;
    }
    Ok(())
}

fn file_target(root: &OwnedFd, path: &str) -> io::Result<OwnedFd> {
    let fd = match in_root(root, path, libc::O_PATH) {
        Ok(fd) => fd,
        Err(e) if e.raw_os_error() == Some(libc::ENOENT) => {
            let (parent, base) = path
                .rsplit_once('/')
                .ok_or_else(|| io::Error::other("invalid file mount target"))?;
            let parent = if parent.is_empty() { "/" } else { parent };
            mkdir_tree(root, parent)?;
            let dir = in_root(root, parent, libc::O_PATH | libc::O_DIRECTORY)?;
            let name = string(base)?;
            let new = unsafe {
                libc::openat(
                    dir.as_raw_fd(),
                    name.as_ptr(),
                    libc::O_WRONLY
                        | libc::O_CREAT
                        | libc::O_EXCL
                        | libc::O_NOFOLLOW
                        | libc::O_CLOEXEC,
                    0o644,
                )
            };
            if new >= 0 {
                drop(sys::fd(new, "create file mountpoint")?);
            } else if io::Error::last_os_error().kind() != io::ErrorKind::AlreadyExists {
                return Err(io::Error::last_os_error());
            }
            in_root(root, path, libc::O_PATH)?
        }
        Err(e) => return Err(e),
    };
    let file = std::fs::File::from(fd);
    if !file.metadata()?.is_file() {
        return Err(io::Error::other("expected a regular file mountpoint"));
    }
    Ok(file.into())
}

fn mount_at(root: &OwnedFd, entry: &Mount, transport: Transport) -> io::Result<()> {
    if entry.kind == gflux_abi::launch::FILE_EXPORT {
        let target = file_target(root, &entry.target)?;
        return transport.mount_export_node(&entry.source, &fd_path(&target), entry.flags, true);
    }
    mkdir_tree(root, &entry.target)?;
    let target = in_root(root, &entry.target, libc::O_PATH | libc::O_DIRECTORY)?;
    if entry.kind == gflux_abi::launch::EXPORT_FILESYSTEM || entry.kind == "virtiofs" {
        transport.mount_export(&entry.source, &fd_path(&target), entry.flags)?;
    } else {
        let (source, kind, data) = (
            string(&entry.source)?,
            string(&entry.kind)?,
            string(&entry.data)?,
        );
        sys::mount(
            Some(&source),
            &fd_path(&target),
            Some(&kind),
            entry.flags,
            (!entry.data.is_empty()).then_some(&*data),
        )?;
    }
    Ok(())
}

fn bind_runtime(root: &OwnedFd, source: &str, target: &str) -> io::Result<bool> {
    let fd = match in_root(root, target, libc::O_PATH) {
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
    sys::bind_mount(
        &string(source)?,
        &fd_path(&fd),
        libc::MS_RDONLY | libc::MS_NODEV | libc::MS_NOSUID,
    )?;
    Ok(true)
}

fn install_runtime(root: &OwnedFd) -> io::Result<()> {
    #[cfg(target_arch = "x86_64")]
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

fn path_policy(path: &str, masked: bool) -> io::Result<()> {
    let root = open_root()?;
    let fd = match in_root(&root, path, libc::O_PATH) {
        Err(error) if error.raw_os_error() == Some(libc::ENOENT) => return Ok(()),
        result => result?,
    };
    let mut stat: libc::stat = unsafe { std::mem::zeroed() };
    check(
        unsafe { libc::fstat(fd.as_raw_fd(), &mut stat) } as _,
        "policy inode",
    )?;
    let directory = stat.st_mode & libc::S_IFMT == libc::S_IFDIR;
    if masked && directory {
        return sys::mount(
            Some(c"tmpfs"),
            &fd_path(&fd),
            Some(c"tmpfs"),
            libc::MS_RDONLY | libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
            Some(c"mode=000,size=4k"),
        );
    }
    let empty = if masked {
        Some(sys::fd(
            unsafe { libc::open(c"/gflux-mask-file".as_ptr(), libc::O_PATH | libc::O_CLOEXEC) },
            "mask inode",
        )?)
    } else {
        None
    };
    let source = empty.as_ref().unwrap_or(&fd);
    let flags =
        libc::AT_EMPTY_PATH | libc::O_CLOEXEC | 1 | if !masked && directory { 0x8000 } else { 0 };
    let tree = sys::fd(
        check(
            unsafe { libc::syscall(libc::SYS_open_tree, source.as_raw_fd(), c"".as_ptr(), flags) },
            "clone policy mount",
        )? as _,
        "policy tree",
    )?;
    let attr = MountAttr {
        set: 1 | if masked { 2 | 4 | 8 } else { 0 },
        ..MountAttr::default()
    };
    check(
        unsafe {
            libc::syscall(
                libc::SYS_mount_setattr,
                tree.as_raw_fd(),
                c"".as_ptr(),
                libc::AT_EMPTY_PATH | 0x8000,
                &attr,
                std::mem::size_of::<MountAttr>(),
            )
        },
        "policy attributes",
    )?;
    check(
        unsafe {
            libc::syscall(
                libc::SYS_move_mount,
                tree.as_raw_fd(),
                c"".as_ptr(),
                fd.as_raw_fd(),
                c"".as_ptr(),
                4 | 0x40,
            )
        },
        "attach policy mount",
    )?;
    Ok(())
}

fn setup_dev(root: &OwnedFd) -> io::Result<()> {
    let directory = in_root(root, "/dev", libc::O_PATH | libc::O_DIRECTORY)?;
    for (name, major, minor) in [
        ("null", 1, 3),
        ("zero", 1, 5),
        ("full", 1, 7),
        ("random", 1, 8),
        ("urandom", 1, 9),
        ("tty", 5, 0),
    ] {
        let name = string(name)?;
        if unsafe {
            libc::mknodat(
                directory.as_raw_fd(),
                name.as_ptr(),
                libc::S_IFCHR | 0o666,
                libc::makedev(major, minor),
            )
        } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
        check(
            unsafe { libc::fchmodat(directory.as_raw_fd(), name.as_ptr(), 0o666, 0) } as _,
            "device permissions",
        )?;
    }
    for (name, target) in [("fd", "/proc/self/fd"), ("ptmx", "pts/ptmx")] {
        if unsafe {
            libc::symlinkat(
                string(target)?.as_ptr(),
                directory.as_raw_fd(),
                string(name)?.as_ptr(),
            )
        } != 0
            && io::Error::last_os_error().raw_os_error() != Some(libc::EEXIST)
        {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}

pub fn setup(config: &Launch, transport: Transport) -> io::Result<()> {
    sys::mkdir("/proc", 0o555)?;
    sys::mount(
        Some(c"proc"),
        c"/proc",
        Some(c"proc"),
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )?;
    sys::mkdir(ROOT, 0o700)?;
    transport.mount_export(
        "gflux-root",
        c"/gflux-root",
        libc::MS_NODEV
            | libc::MS_NOSUID
            | if config.flags & ROOT_READONLY != 0 {
                libc::MS_RDONLY
            } else {
                0
            },
    )?;
    let root = open_root()?;
    for mount in &config.mounts {
        mount_at(&root, mount, transport)
            .map_err(|error| io::Error::other(format!("mount {}: {error}", mount.target)))?;
        if mount.target == "/dev" && mount.kind == "tmpfs" {
            setup_dev(&root)?;
        }
    }
    if config.flags & IMMUTABLE_EXEC != 0 {
        #[cfg(target_arch = "x86_64")]
        check(
            unsafe {
                libc::syscall(
                    libc::SYS_arch_prctl,
                    gflux_abi::launch::IMMUTABLE_ROOT_REQUEST,
                    root.as_raw_fd(),
                )
            },
            "immutable root",
        )?;
        #[cfg(not(target_arch = "x86_64"))]
        return Err(io::Error::other(
            "immutable execution image ABI is unavailable on this ISA",
        ));
    } else {
        install_runtime(&root)?;
    }
    if !config.masked_paths.is_empty() {
        let _ = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .create_new(true)
            .open("/gflux-mask-file")?;
    }
    for path in &config.masked_paths {
        path_policy(path, true)?;
    }
    for path in &config.readonly_paths {
        path_policy(path, false)?;
    }
    Ok(())
}
