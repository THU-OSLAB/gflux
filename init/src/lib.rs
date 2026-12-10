//! Container policy executes inside the guest. Only the manager reads OCI JSON;
//! both host implementations provide resources for the same launch contract.
mod agent;
mod control;
mod credentials;
mod devices;
mod exec;
mod filesystem;
mod host;
mod mount;
mod namespace;
mod net;
mod reaper;
mod seccomp;
mod stdio;
mod syscall;
mod transport;

use control::CONTROL;
use gflux_abi::launch;
use std::io;
use std::os::fd::AsRawFd;

pub use agent::run as agent;
pub use control::publish;
pub use host::Host;

/// Run one prepared guest instance and return the application exit status.
///
/// Must run as a single-threaded program in the guest bootstrap mount view.
/// The Linux host mounts the resources prepared by the host process; uos mode
/// starts as PID 1 and acquires its resources from named device exports.
pub fn run(mode: Host) -> io::Result<u8> {
    namespace::verify(mode)?;
    let diagnostic = syscall::fd(
        unsafe { libc::fcntl(2, libc::F_DUPFD_CLOEXEC, 3) },
        "diagnostic descriptor",
    )?;
    mount::mkdir(CONTROL, 0o700)?;
    if mode == Host::Uos {
        mode.mount_export_node(
            "gflux-control",
            c"/gflux-control",
            libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
            false,
        )?;
    }
    let mut config =
        control::load().map_err(|error| io::Error::other(format!("load launch: {error}")))?;
    let gated = config.flags & launch::WAIT_FOR_START != 0;
    if mode == Host::Linux {
        if gated {
            // The manager owns the container network namespace: the host
            // process already joined it, and gflux0 binds its interface. The
            // guest's initial namespace is the container's network view, so
            // the workload must not unshare an empty one.
            config.namespaces &= !(libc::CLONE_NEWNET as u32);
        } else {
            // A launch without a start gate has no start-time contract;
            // configure the device before the workload unshares.
            net::configure()?;
        }
    }
    // An OCI container on the Linux host serves `runtime exec`; the agent
    // starts before the workload namespaces exist so it stays outside them.
    let agent = (mode == Host::Linux && config.flags & launch::WAIT_FOR_START != 0)
        .then(agent::Agent::spawn)
        .transpose()?;
    namespace::enter(&config)?;
    let mut console = stdio::Console::prepare(&config, mode)?;
    let child = syscall::check(unsafe { libc::fork() } as _, "application fork")? as i32;
    if child == 0 {
        console.close_child_read_end();
        if let Err(error) = exec::exec(&config, mode, &console, diagnostic.as_raw_fd()) {
            let message = format!("[gflux-oci] failed: {error}\n");
            let _ = publish("failed", &message);
            unsafe {
                libc::write(
                    diagnostic.as_raw_fd(),
                    message.as_ptr().cast(),
                    message.len(),
                );
                if let Some(handshake) = console.handshake_write() {
                    libc::write(handshake, b"E".as_ptr().cast(), 1);
                }
                libc::_exit(126);
            }
        }
        unsafe {
            libc::_exit(126);
        }
    }
    reaper::install(child, mode)?;
    console.close_child_ends();
    let handshake = console.take_handshake_read()?;
    if gated {
        control::await_start(handshake.as_raw_fd())?;
        if mode == Host::Linux {
            if let Err(error) = net::configure() {
                // The workload is still blocked at the gate; publish the
                // reason before closing it so it reports the same message.
                let _ = control::publish("failed", &format!("{error}\n"));
                return Err(error);
            }
        }
        control::release_start(handshake.as_raw_fd())?;
    }
    control::await_exec(&handshake)?;
    if let Some(agent) = agent {
        agent.attach(child)?;
    }
    publish("started", "started\n")?;
    let status = match mode {
        Host::Linux if console.terminal() => reaper::reap(child)?,
        Host::Linux => transport::raw_wait(child, [0, 1, 2], console.pipes_mut())?,
        Host::Uos if console.terminal() => {
            transport::terminal_wait(child, &console.ports()[0], console.tty_ref().unwrap())?
        }
        Host::Uos => {
            let (ports, pipes) = console.stream_parts();
            transport::stream_wait(child, ports, pipes)?
        }
    };
    reaper::release(child);
    let status = if libc::WIFEXITED(status) {
        libc::WEXITSTATUS(status)
    } else {
        128 + libc::WTERMSIG(status)
    } as u8;
    unsafe {
        libc::sync();
    }
    publish("result", &format!("exit {status}\n"))?;
    Ok(status)
}
