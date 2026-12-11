//! Host end of the exec agent channel: one listening SOCK_SEQPACKET socket per
//! container in its runtime state directory. The supervisor creates it and the
//! host process inherits it; each `runtime exec` proxy connects to it, and the
//! guest kernel hands every connection to the agent.
use rustix::net::{AddressFamily, SocketAddrUnix, SocketFlags, SocketType};
use std::fs::File;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};
use std::path::Path;

/// Run `operation` on the socket address in `state`. The address names the
/// directory through an open descriptor, since runtime state paths can exceed
/// the 108 bytes of a Unix socket path.
fn at<T>(state: &Path, operation: impl FnOnce(&SocketAddrUnix) -> io::Result<T>) -> io::Result<T> {
    let directory = File::open(state)?;
    let address = SocketAddrUnix::new(format!(
        "/proc/self/fd/{}/agent.sock",
        directory.as_raw_fd()
    ))?;
    operation(&address)
}

fn socket() -> io::Result<OwnedFd> {
    Ok(rustix::net::socket_with(
        AddressFamily::UNIX,
        SocketType::SEQPACKET,
        SocketFlags::CLOEXEC,
        None,
    )?)
}

/// Create the container's listening socket.
pub(crate) fn listen(state: &Path) -> io::Result<OwnedFd> {
    let listener = socket()?;
    at(state, |address| Ok(rustix::net::bind(&listener, address)?))?;
    rustix::net::listen(&listener, 64)?;
    Ok(listener)
}

/// Connect to the agent of the container whose state directory is `state`.
pub(crate) fn connect(state: &Path) -> io::Result<OwnedFd> {
    let connection = socket()?;
    at(state, |address| {
        Ok(rustix::net::connect(&connection, address)?)
    })?;
    Ok(connection)
}

/// Ask the guest to kill its application. The supervisor remains available
/// to reap init after it has flushed and unmounted the persistent upper.
pub(crate) fn kill_workload(state: &Path) -> io::Result<()> {
    let socket = rustix::net::socket_with(
        AddressFamily::UNIX,
        SocketType::SEQPACKET,
        SocketFlags::CLOEXEC | SocketFlags::NONBLOCK,
        None,
    )?;
    at(state, |address| Ok(rustix::net::connect(&socket, address)?))?;
    rustix::net::send(
        &socket,
        &gflux_abi::linux::agent::Message::KillWorkload.encode(),
        rustix::net::SendFlags::NOSIGNAL,
    )?;
    Ok(())
}
