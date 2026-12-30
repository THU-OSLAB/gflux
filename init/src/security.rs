//! Guest LSM policy loading, exec transitions, and seccomp filter installation.
use crate::mount;
use crate::syscall::check;
use rustix::mount::{UnmountFlags, unmount};
use std::{fs, io};

/// Load an optional AppArmor or SELinux policy into the private guest kernel once.
pub(crate) fn load() -> io::Result<()> {
    let apparmor = crate::control::security_policy("apparmor")?;
    let selinux = crate::control::security_policy("selinux")?;
    let (module, kind, path, policy) = match (apparmor, selinux) {
        (Some(_), Some(_)) => {
            return Err(io::Error::other(
                "apparmor and selinux policies cannot both be loaded",
            ));
        }
        (Some(bytes), None) => (
            "apparmor",
            c"securityfs",
            "/gflux-security/apparmor/.load",
            bytes,
        ),
        (None, Some(bytes)) => ("selinux", c"selinuxfs", "/gflux-security/load", bytes),
        (None, None) => return Ok(()),
    };
    mount::mkdir("/gflux-security", 0o700)?;
    mount::mount(
        Some(c"none"),
        c"/gflux-security",
        Some(kind),
        libc::MS_NOSUID | libc::MS_NODEV | libc::MS_NOEXEC,
        None,
    )?;
    fs::write(path, policy)
        .map_err(|e| io::Error::other(format!("load {} policy: {e}", kind.to_string_lossy())))?;
    unmount("/gflux-security", UnmountFlags::empty())?;
    fs::write("/gflux-security/active", module)
}

/// Queue the AppArmor profile or SELinux label transition on the trusted
/// bootstrap procfs before entering the workload root.
pub(crate) fn on_exec(process: &gflux_abi::launch::Launch) -> io::Result<()> {
    use std::io::Write;
    let (module, path, value) = match (&process.apparmor_profile, &process.selinux_label) {
        (Some(_), Some(_)) => {
            return Err(io::Error::other("apparmor and selinux cannot both be set"));
        }
        (Some(profile), None) => (
            "apparmor",
            "/proc/thread-self/attr/apparmor/exec",
            format!("exec {profile}"),
        ),
        (None, Some(label)) => ("selinux", "/proc/thread-self/attr/exec", label.clone()),
        (None, None) => return Ok(()),
    };
    if !fs::read_to_string("/gflux-security/active").is_ok_and(|active| active == module) {
        return Err(io::Error::other(format!(
            "{module} policy not loaded in this guest"
        )));
    }
    fs::OpenOptions::new()
        .write(true)
        .open(path)?
        .write_all(value.as_bytes())
}

/// Install a manager-compiled classic BPF seccomp filter (`SECCOMP_SET_MODE_FILTER`)
/// on the calling thread. No-op when `program` is empty.
pub(crate) fn install_seccomp(program: &[u64]) -> io::Result<()> {
    if program.is_empty() {
        return Ok(());
    }
    let filter = libc::sock_fprog {
        len: program.len().try_into().map_err(io::Error::other)?,
        filter: program.as_ptr().cast::<libc::sock_filter>().cast_mut(),
    };
    // SAFETY: the aligned program slice and filter descriptor remain live until
    // the guest kernel copies and verifies the entire classic BPF program.
    check(
        unsafe {
            libc::syscall(
                libc::SYS_seccomp,
                libc::SECCOMP_SET_MODE_FILTER,
                0u32,
                &filter,
            )
        },
        "install seccomp filter",
    )?;
    Ok(())
}
