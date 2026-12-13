//! Namespace, hostname and sysctl setup performed by the trusted init.
use crate::control::CONTROL;
use crate::host::Host;
use crate::mount;
use gflux_abi::launch::Launch;
use rustix::termios::{Winsize, tcsetwinsize};
use rustix::thread::{UnshareFlags, unshare_unsafe};
use std::io;

fn unshare_namespaces(flags: UnshareFlags) -> io::Result<()> {
    // SAFETY: init is single-threaded and the launch contract admits only
    // namespace flags, never CLONE_FILES, CLONE_FS or CLONE_SYSVSEM.
    unsafe { unshare_unsafe(flags) }.map_err(Into::into)
}

/// Reject a process that was not started in the environment its host prepared.
pub fn verify(mode: Host) -> io::Result<()> {
    if mode == Host::Uos && !rustix::process::getpid().is_init() {
        return Err(io::Error::other("uos init requires PID 1"));
    }
    if mode == Host::Linux
        && !std::fs::read_to_string("/proc/self/mountinfo")?
            .lines()
            .any(|line| {
                line.split_whitespace().nth(4) == Some(CONTROL) && line.contains(" - gflux_hostfs ")
            })
    {
        return Err(io::Error::other(
            "Linux init requires its host control mount",
        ));
    }
    Ok(())
}

/// Enter the workload's initial namespaces and finalize the private mount view.
pub fn enter(config: &Launch, member: bool) -> io::Result<()> {
    // Root the workload's cgroup namespace at its final membership.
    let initial_namespaces = if config.devices.is_empty() && !member {
        config.namespaces
    } else {
        config.namespaces & !UnshareFlags::NEWCGROUP.bits()
    };
    unshare_namespaces(UnshareFlags::from_bits_retain(initial_namespaces))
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

/// Enter the cgroup namespace of the workload's device policy group.
pub fn enter_cgroup_namespace() -> io::Result<()> {
    unshare_namespaces(UnshareFlags::NEWCGROUP)
        .map_err(|error| io::Error::other(format!("workload cgroup namespace: {error}")))
}

/// Replace the controlling terminal's size.
pub fn set_terminal_size(width: u16, height: u16) -> io::Result<()> {
    let size = Winsize {
        ws_col: width,
        ws_row: height,
        ws_xpixel: 0,
        ws_ypixel: 0,
    };
    tcsetwinsize(std::io::stdin(), size)
        .map_err(|error| io::Error::other(format!("console size: {error}")))
}
