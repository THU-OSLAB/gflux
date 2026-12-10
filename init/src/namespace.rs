//! Namespace, hostname and sysctl setup performed by the trusted init.
use crate::control::CONTROL;
use crate::host::Host;
use crate::mount;
use crate::syscall::check;
use gflux_abi::launch::Launch;
use std::io;

/// Reject a process that was not started in the environment its host prepared.
pub fn verify(mode: Host) -> io::Result<()> {
    if mode == Host::Uos && unsafe { libc::getpid() } != 1 {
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
        config.namespaces & !(libc::CLONE_NEWCGROUP as u32)
    };
    check(
        unsafe { libc::unshare(initial_namespaces as _) } as _,
        "workload namespaces",
    )?;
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
        check(
            unsafe { libc::sethostname(config.hostname.as_ptr().cast(), config.hostname.len()) }
                as _,
            "hostname",
        )?;
    }
    Ok(())
}

/// Give the application its own mount namespace rooted at the prepared root.
pub fn enter_mount_namespace() -> io::Result<()> {
    check(
        unsafe { libc::unshare(libc::CLONE_NEWNS) } as _,
        "application mount namespace",
    )?;
    Ok(())
}

/// Enter the cgroup namespace of the workload's device policy group.
pub fn enter_cgroup_namespace() -> io::Result<()> {
    check(
        unsafe { libc::unshare(libc::CLONE_NEWCGROUP) } as _,
        "workload cgroup namespace",
    )?;
    Ok(())
}

/// Replace the controlling terminal's size.
pub fn set_terminal_size(width: u16, height: u16) -> io::Result<()> {
    let size = libc::winsize {
        ws_col: width,
        ws_row: height,
        ws_xpixel: 0,
        ws_ypixel: 0,
    };
    check(
        unsafe { libc::ioctl(0, libc::TIOCSWINSZ, &size) } as _,
        "console size",
    )?;
    Ok(())
}
