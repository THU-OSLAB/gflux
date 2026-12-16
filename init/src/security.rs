//! Load the operator's compiled policy into the private guest kernel once.
use crate::mount;
use rustix::mount::{UnmountFlags, unmount};
use std::{fs, io};

pub(crate) fn load() -> io::Result<()> {
    let (module, kind, path, policy) =
        if let Some(bytes) = crate::control::security_policy("apparmor")? {
            (
                "apparmor",
                c"securityfs",
                "/gflux-security/apparmor/.load",
                bytes,
            )
        } else if let Some(bytes) = crate::control::security_policy("selinux")? {
            ("selinux", c"selinuxfs", "/gflux-security/load", bytes)
        } else {
            return Ok(());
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

/// Set the transition on the trusted bootstrap procfs before entering the
/// application's root. SELinux uses the generic attribute on Linux.
pub(crate) fn on_exec(process: &gflux_abi::launch::Launch) -> io::Result<()> {
    use std::io::Write;
    let (module, path, value) = if let Some(profile) = &process.apparmor_profile {
        (
            "apparmor",
            "/proc/thread-self/attr/apparmor/exec",
            format!("exec {profile}"),
        )
    } else if let Some(label) = &process.selinux_label {
        ("selinux", "/proc/thread-self/attr/exec", label.clone())
    } else {
        return Ok(());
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
