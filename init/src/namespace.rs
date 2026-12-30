//! Namespace, hostname and sysctl setup performed by the trusted init.
use crate::mount;
use gflux_abi::boot::control::{CONTROL_MOUNT, HOSTFS_FSTYPE};
use gflux_abi::launch::Launch;
use rustix::thread::{UnshareFlags, unshare_unsafe};
use std::io;

fn unshare_namespaces(flags: UnshareFlags) -> io::Result<()> {
    // SAFETY: init and the pre-exec child are single-threaded when unsharing namespaces.
    unsafe { unshare_unsafe(flags) }.map_err(Into::into)
}

/// Reject a process that was not started in the host-prepared control mount view.
pub fn verify() -> io::Result<()> {
    let fstype_marker = format!(" - {HOSTFS_FSTYPE} ");
    if !std::fs::read_to_string("/proc/self/mountinfo")?
        .lines()
        .any(|line| {
            line.split_whitespace().nth(4) == Some(CONTROL_MOUNT) && line.contains(&fstype_marker)
        })
    {
        return Err(io::Error::other(
            "Linux init requires its host control mount",
        ));
    }
    Ok(())
}

/// Enter the workload's initial namespaces, apply network sysctls, and privatize `/`.
pub fn enter(config: &Launch, member: bool) -> io::Result<()> {
    // Defer CLONE_NEWCGROUP when the child must first join its policy cgroup.
    let initial_namespaces = if config.devices.is_empty()
        && !member
        && config.flags & gflux_abi::launch::GUEST_LIMITS == 0
    {
        config.namespaces
    } else {
        config.namespaces & !UnshareFlags::NEWCGROUP.bits()
    };
    unshare_namespaces(UnshareFlags::from_bits_retain(
        initial_namespaces & !gflux_abi::launch::NEWUSER,
    ))
    .map_err(|error| io::Error::other(format!("workload namespaces: {error}")))?;
    if let Some(port) = config.port_start {
        std::fs::write(
            "/proc/sys/net/ipv4/ip_unprivileged_port_start",
            port.to_string(),
        )?;
    }
    if let Some((low, high)) = config.ping_group_range {
        std::fs::write(
            "/proc/sys/net/ipv4/ping_group_range",
            format!("{low} {high}"),
        )?;
    }
    mount::mount(None, c"/", None, libc::MS_REC | libc::MS_PRIVATE, None)?;
    if !config.hostname.is_empty() {
        rustix::system::sethostname(config.hostname.as_bytes())
            .map_err(|error| io::Error::other(format!("hostname: {error}")))?;
    }
    Ok(())
}

/// Give the application its own mount namespace rooted at the prepared root.
pub fn enter_mount_namespace() -> io::Result<()> {
    unshare_namespaces(UnshareFlags::NEWNS)
        .map_err(|error| io::Error::other(format!("application mount namespace: {error}")))
}

/// Enter the cgroup namespace of the workload's device/resource policy group.
pub fn enter_cgroup_namespace() -> io::Result<()> {
    unshare_namespaces(UnshareFlags::NEWCGROUP)
        .map_err(|error| io::Error::other(format!("workload cgroup namespace: {error}")))
}
