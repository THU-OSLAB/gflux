//! Apply the launch policy prepared by the manager inside the guest.
mod agent;
mod cgroup;
mod control;
mod credentials;
mod devices;
mod exec;
mod filesystem;
mod member;
mod mount;
mod namespace;
mod net;
mod reaper;
mod security;
mod stdio;
mod syscall;
mod transport;
mod userns;

use gflux_abi::boot::control::{
    CONTROL_EXPORT, CONTROL_MOUNT, MARKER_FLUSHING, MARKER_RESULT, MARKER_STARTED, POD_MOUNT,
};
use gflux_abi::launch;
use std::io;
use std::os::fd::{AsFd, AsRawFd};
use stdio::ConsoleIo;

pub use agent::run as agent;
pub use control::{publish, publish_failure};

/// Install the sandbox control mount from the manager's one-way publication view.
pub fn pod_control() -> io::Result<()> {
    mount::mkdir(CONTROL_MOUNT, 0o700)?;
    let source = syscall::string(&format!("{POD_MOUNT}/control"))?;
    let target = syscall::string(CONTROL_MOUNT)?;
    mount::mount(Some(&source), &target, None, libc::MS_BIND, None)
}

/// Run one prepared guest instance and return the application exit status.
///
/// Must run as a single-threaded program in the guest bootstrap mount view.
pub fn run() -> io::Result<u8> {
    run_container(None)
}

/// Start a Pod member using only the exports installed for its ID by the manager.
pub fn run_member(id: &str) -> io::Result<u8> {
    let root = member::exports(id)?;
    let target = syscall::string(CONTROL_MOUNT)?;
    member::bind(
        &root,
        CONTROL_EXPORT,
        &target,
        libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
    )?;
    let result = run_container(Some(id));
    if let Err(e) = &result {
        let _ = publish_failure(&format!("{e}\n"));
    }
    result
}

fn run_container(member: Option<&str>) -> io::Result<u8> {
    namespace::verify()?;
    if member.is_none() {
        security::load()?;
    }
    let diagnostic = rustix::io::fcntl_dupfd_cloexec(std::io::stderr(), 3)
        .map_err(|error| io::Error::other(format!("diagnostic descriptor: {error}")))?;
    mount::mkdir(CONTROL_MOUNT, 0o700)?;
    let mut config =
        control::load().map_err(|error| io::Error::other(format!("load launch: {error}")))?;
    let gated = config.flags & launch::WAIT_FOR_START != 0;
    if gated {
        // The manager owns the container network namespace: the host process
        // already joined it, and gflux0 binds its interface. The guest's
        // initial namespace is the container's network view, so the workload
        // must not unshare an empty one.
        config.namespaces &= !(libc::CLONE_NEWNET as u32);
    } else {
        // A launch without a start gate has no start-time contract; configure
        // the device before the workload unshares.
        net::configure()?;
    }
    // An OCI container on the Linux host serves `runtime exec`; the agent
    // starts before the workload namespaces exist so it stays outside them.
    let mut agent = (member.is_none() && gated)
        .then(agent::Agent::spawn)
        .transpose()?;
    // The map helper must not become PID 1 in the new application namespace.
    let userns = if config.namespaces & launch::NEWUSER != 0 {
        Some(userns::create(&config.uid_map, &config.gid_map)?)
    } else {
        None
    };
    namespace::enter(&config, member.is_some())?;
    let upper = filesystem::prepare_upper(config.flags & launch::ROOT_OVERLAY != 0)?;
    let (console, child_console) = stdio::Console::prepare(&config)?;
    let parent = member
        .map(|_| {
            rustix::process::pidfd_open(
                rustix::process::getpid(),
                rustix::process::PidfdFlags::empty(),
            )
        })
        .transpose()?;
    // SAFETY: init is single-threaded at fork time and the child never returns to the parent path.
    let raw_child = unsafe { libc::fork() };
    let child = syscall::check(raw_child as _, "application fork")? as i32;
    if child == 0 {
        // Do not run Agent::drop in the child; parent owns the agent process.
        std::mem::forget(agent);
        drop(console);
        if let Err(error) = exec::exec(
            &config,
            &child_console,
            diagnostic.as_raw_fd(),
            member,
            parent.as_ref(),
            userns.as_ref(),
            upper.as_deref(),
        ) {
            let message = format!("[gflux-oci] failed: {error}\n");
            let _ = publish_failure(&message);
            let _ = rustix::io::write(&diagnostic, message.as_bytes());
            let _ = rustix::io::write(&child_console.handshake, b"E");
        }
        // SAFETY: post-fork child terminates directly without parent destructors or stdio flushes.
        unsafe {
            libc::_exit(126);
        }
    }
    // Declared after `console` and `agent` so early error returns kill and reap
    // the child before closing `console.handshake` (avoiding a race on
    // `/gflux-control/failed`) and before stopping the agent.
    let mut child_guard = ChildGuard(Some(child));
    reaper::install(child)?;
    drop((child_console, diagnostic, parent, userns));
    if gated {
        control::await_start(console.handshake.as_fd())?;
        if member.is_none() {
            net::configure()?;
        }
        control::release_start(console.handshake.as_fd())?;
    }
    control::await_exec(console.handshake)?;
    if let Some(agent) = agent.as_mut() {
        agent.attach(child)?;
    }
    publish(MARKER_STARTED, "started\n")?;
    let raw_status = match console.io {
        ConsoleIo::Pipes(pipes) => transport::relay_and_wait(
            child,
            [
                std::io::stdin().as_fd(),
                std::io::stdout().as_fd(),
                std::io::stderr().as_fd(),
            ],
            pipes,
        )?,
        ConsoleIo::Terminal => reaper::reap(child)?,
    };
    child_guard.mark_reaped();
    let status = reaper::exit_status_code(raw_status);
    if let Some(target) = upper {
        // Once the workload has stopped, a slow filesystem flush must be
        // allowed to finish even if the runtime's signal deadline expires.
        publish(MARKER_FLUSHING, "flushing\n")?;
        // The exec agent pins the workload root even after its PID has exited.
        if let Some(agent) = agent.as_mut() {
            agent.stop()?;
        }
        filesystem::finish_upper(&target)?;
    }
    rustix::fs::sync();
    publish(MARKER_RESULT, &format!("exit {status}\n"))?;
    Ok(status)
}

/// Ensures signal forwarding is released and any unreaped child is killed and
/// reaped on early error return. Holds `Some(pid)` while the child is live.
struct ChildGuard(Option<i32>);

impl ChildGuard {
    fn mark_reaped(&mut self) {
        if let Some(pid) = self.0.take() {
            reaper::release(pid);
        }
    }
}

impl Drop for ChildGuard {
    fn drop(&mut self) {
        if let Some(pid) = self.0.take() {
            reaper::release(pid);
            reaper::kill_and_reap(pid);
        }
    }
}
