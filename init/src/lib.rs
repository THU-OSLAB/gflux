//! Container policy executes inside the guest. Only the manager reads OCI JSON;
//! both host implementations provide resources for the same launch contract.
mod agent;
mod control;
mod credentials;
mod devices;
mod exec;
mod filesystem;
mod host;
mod member;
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
use std::os::fd::{AsFd, AsRawFd};

pub use agent::run as agent;
pub use control::publish;
pub use host::Host;

/// Install the sandbox control mount from the manager's one-way publication view.
pub fn pod_control() -> io::Result<()> {
    mount::mkdir(CONTROL, 0o700)?;
    mount::mount(
        Some(c"/gflux-pod/control"),
        c"/gflux-control",
        None,
        libc::MS_BIND,
        None,
    )
}

/// Run one prepared guest instance and return the application exit status.
///
/// Must run as a single-threaded program in the guest bootstrap mount view.
/// The Linux host mounts the resources prepared by the host process; uos mode
/// starts as PID 1 and acquires its resources from named device exports.
pub fn run(mode: Host) -> io::Result<u8> {
    run_container(mode, None)
}

/// Start a member using only the exports installed for its ID by the manager.
pub fn run_member(id: &str) -> io::Result<u8> {
    let root = member::exports(id)?;
    member::bind(
        &root,
        "gflux-control",
        c"/gflux-control",
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
    )?;
    let result = run_container(Host::Linux, Some(id));
    if let Err(e) = &result {
        let _ = publish("failed", &e.to_string());
    }
    result
}

fn run_container(mode: Host, member: Option<&str>) -> io::Result<u8> {
    namespace::verify(mode)?;
    let diagnostic = rustix::io::fcntl_dupfd_cloexec(std::io::stderr(), 3)
        .map_err(|error| io::Error::other(format!("diagnostic descriptor: {error}")))?;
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
    let agent =
        (member.is_none() && mode == Host::Linux && config.flags & launch::WAIT_FOR_START != 0)
            .then(agent::Agent::spawn)
            .transpose()?;
    namespace::enter(&config, member.is_some())?;
    let has_upper = config.flags & launch::ROOT_OVERLAY != 0;
    filesystem::prepare_attachments(has_upper)?;
    let mut console = stdio::Console::prepare(&config, mode)?;
    let parent = member
        .map(|_| {
            rustix::process::pidfd_open(
                rustix::process::getpid(),
                rustix::process::PidfdFlags::empty(),
            )
        })
        .transpose()?;
    // SAFETY: init is single-threaded; the forked child only runs
    // async-signal-safe setup until it replaces itself with the workload.
    let raw_child = unsafe { libc::fork() };
    let child = syscall::check(raw_child as _, "application fork")? as i32;
    if child == 0 {
        console.close_child_read_end();
        if let Err(error) = exec::exec(
            &config,
            mode,
            &console,
            diagnostic.as_raw_fd(),
            member,
            parent.as_ref(),
        ) {
            let message = format!("[gflux-oci] failed: {error}\n");
            let _ = publish("failed", &message);
            let _ = rustix::io::write(&diagnostic, message.as_bytes());
            if let Some(handshake) = console.handshake_write() {
                let _ = rustix::io::write(handshake, b"E");
            }
        }
        // SAFETY: terminate the forked child immediately without running
        // parent atexit handlers or flushing inherited buffers.
        unsafe {
            libc::_exit(126);
        }
    }
    reaper::install(child, mode)?;
    console.close_child_ends();
    let handshake = console.take_handshake_read()?;
    if gated {
        control::await_start(handshake.as_fd())?;
        if member.is_none()
            && mode == Host::Linux
            && let Err(error) = net::configure()
        {
            // The workload is still blocked at the gate; publish the
            // reason before closing it so it reports the same message.
            let _ = control::publish("failed", &format!("{error}\n"));
            return Err(error);
        }
        control::release_start(handshake.as_fd())?;
    }
    control::await_exec(&handshake)?;
    let mut agent = agent.map(|agent| agent.attach(child)).transpose()?;
    publish("started", "started\n")?;
    let status = match mode {
        Host::Linux if console.terminal() => reaper::reap(child)?,
        Host::Linux => {
            let stdin = std::io::stdin();
            let stdout = std::io::stdout();
            let stderr = std::io::stderr();
            transport::raw_wait(
                child,
                [stdin.as_fd(), stdout.as_fd(), stderr.as_fd()],
                console.pipes_mut(),
            )?
        }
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
    if has_upper {
        // Once the workload has stopped, a slow filesystem flush must be
        // allowed to finish even if the runtime's signal deadline expires.
        publish("flushing", "flushing\n")?;
        // The exec agent pins the workload root even after its PID has exited.
        if let Some(agent) = agent.as_mut() {
            agent.kill()?;
            agent.wait()?;
        }
        filesystem::finish_attachments()?;
    }
    rustix::fs::sync();
    publish("result", &format!("exit {status}\n"))?;
    Ok(status)
}
