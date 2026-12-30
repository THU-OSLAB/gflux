//! `runtime exec`: one more process in a running container, created by the
//! guest exec agent. A proxy process stands in for it on the host, as the runc
//! exec process does for the shim: its PID goes to the pid file, it relays
//! stdio, signals and window size, and it exits with the guest process's
//! status. The shim reaps it and signals it directly for `kill --exec`.
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::process::ExitStatusExt;
use std::path::{Path, PathBuf};
use std::process::ExitStatus;

use gflux_abi::agent::{DATA_MAX, MESSAGE_MAX, Message};
use rustix::fs::{OFlags, fcntl_getfl, fcntl_setfl};
use rustix::pipe::{PipeFlags, pipe_with};
use rustix::process::{ioctl_tiocsctty, setsid};
use rustix::termios::tcgetwinsize;
use tokio::process::Command;
use tokio::select;

use crate::launch::agent;
use crate::oci::exec_request;
use crate::platform::fd::{self, AsyncFdIo};
use crate::platform::pty;
use crate::runtime::containerd;
use crate::runtime::member;
use crate::runtime::signal::Relay;
use crate::runtime::state::error;

/// The options containerd's runc shim passes to `exec`.
pub(super) struct ExecOptions {
    process: PathBuf,
    detach: bool,
    pid_file: Option<PathBuf>,
    console_socket: Option<PathBuf>,
}

impl ExecOptions {
    pub(super) fn parse(args: &[String]) -> io::Result<Self> {
        let mut process = None;
        let mut detach = false;
        let mut pid_file = None;
        let mut console_socket = None;
        let mut args = args.iter();
        while let Some(option) = args.next() {
            let mut value = || {
                args.next()
                    .map(PathBuf::from)
                    .ok_or_else(|| error("missing exec option value"))
            };
            match option.as_str() {
                "--process" | "-p" => process = Some(value()?),
                "--detach" | "-d" => detach = true,
                "--pid-file" => pid_file = Some(value()?),
                "--console-socket" => console_socket = Some(value()?),
                _ => return Err(error("unsupported exec option")),
            }
        }
        Ok(Self {
            process: process.ok_or_else(|| error("exec requires --process"))?,
            detach,
            pid_file,
            console_socket,
        })
    }
}

/// Start the proxy and return once the guest process runs; without
/// `--detach`, wait for it and return its status.
pub(super) async fn exec(state: &Path, options: &ExecOptions, guard: File) -> io::Result<u8> {
    let (report, report_end) = pipe_with(PipeFlags::CLOEXEC)?;
    let mut command = Command::new(env::current_exe()?);
    command
        .arg("__exec")
        .arg(state)
        .arg(&options.process)
        .arg(report_end.as_raw_fd().to_string());
    if let Some(socket) = &options.console_socket {
        command.arg(socket);
    }
    fd::inherit(command.as_std_mut(), vec![report_end]);
    // For --detach the shim is the subreaper. Tokio's Child::drop calls
    // try_wait and can consume a short-lived proxy's exit status before
    // reparenting. A std Child leaves that status for the shim.
    let mut proxy = if options.detach {
        Proxy::Detached(command.as_std_mut().spawn()?)
    } else {
        Proxy::Attached(command.spawn()?)
    };
    let pid = proxy.id();
    drop(command);
    let started: io::Result<()> = async {
        let report = nonblocking(report)?;
        let mut reply = Vec::new();
        let mut buffer = [0u8; 4096];
        loop {
            let count = report.read(&mut buffer).await?;
            if count == 0 {
                break;
            }
            reply.extend_from_slice(&buffer[..count]);
        }
        match reply.as_slice() {
            [0] => {}
            [] => return Err(error("exec proxy exited before the process started")),
            reason => {
                return Err(io::Error::other(
                    String::from_utf8_lossy(reason).into_owned(),
                ));
            }
        }
        if let Some(path) = &options.pid_file {
            let mut file = OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(path)?;
            if let Err(e) = write!(file, "{pid}") {
                let _ = fs::remove_file(path);
                return Err(e);
            }
        }
        Ok(())
    }
    .await;
    if let Err(e) = started {
        proxy.abort().await;
        return Err(e);
    }
    // The proxy is attached to this generation. Release the state lock before
    // waiting so other lifecycle commands can signal or stop the workload.
    drop(guard);
    match proxy {
        Proxy::Attached(mut child) => Ok(exit_code(child.wait().await?)),
        Proxy::Detached(_) => Ok(0),
    }
}

enum Proxy {
    Detached(std::process::Child),
    Attached(tokio::process::Child),
}

impl Proxy {
    fn id(&self) -> u32 {
        match self {
            Self::Detached(child) => child.id(),
            Self::Attached(child) => child.id().expect("newly spawned exec proxy"),
        }
    }

    async fn abort(&mut self) {
        match self {
            Self::Detached(child) => {
                let _ = child.kill();
                let _ = child.wait();
            }
            Self::Attached(child) => {
                let _ = child.start_kill();
                let _ = child.wait().await;
            }
        }
    }
}

fn exit_code(status: ExitStatus) -> u8 {
    if let Some(code) = status.code() {
        code as u8
    } else if let Some(signal) = status.signal() {
        128u8.saturating_add(signal as u8)
    } else {
        1
    }
}

/// The proxy: `runtime __exec STATE PROCESS REPORT_FD [CONSOLE_SOCKET]`.
/// It reports one byte 0 on REPORT_FD once the guest process runs, or the
/// failure text, then relays until the guest process exits.
pub(super) async fn proxy(args: Vec<String>) -> io::Result<u8> {
    let [state, process, report, socket @ ..] = args.as_slice() else {
        return Err(error("malformed exec proxy arguments"));
    };
    let report: i32 = report
        .parse()
        .map_err(|_| error("malformed report descriptor"))?;
    // SAFETY: the runtime passed this inherited descriptor to this process alone.
    let mut report = unsafe { File::from_raw_fd(report) };
    match Session::start(
        Path::new(state),
        Path::new(process),
        socket.first().map(Path::new),
    )
    .await
    {
        Ok(session) => {
            report.write_all(&[0])?;
            drop(report);
            session.relay(None).await
        }
        Err(reason) => {
            report.write_all(reason.to_string().as_bytes())?;
            Ok(1)
        }
    }
}

struct Session {
    connection: AsyncFdIo,
    signals: Relay,
    /// The host terminal slave when the process has a terminal; the shim
    /// holds the master.
    terminal: Option<OwnedFd>,
}

async fn send(connection: &AsyncFdIo, message: Message<'_>) -> io::Result<()> {
    let encoded = message.encode();
    let count = connection.write(&encoded).await?;
    if count != encoded.len() {
        return Err(io::Error::other("short exec agent write"));
    }
    Ok(())
}

/// Send while relaying; false when the agent closed the connection, whose
/// last records may still be waiting to be read.
async fn relay_send(connection: &AsyncFdIo, message: Message<'_>) -> io::Result<bool> {
    match send(connection, message).await {
        Err(error) if matches!(error.raw_os_error(), Some(libc::EPIPE | libc::ECONNRESET)) => {
            Ok(false)
        }
        other => other.map(|()| true),
    }
}

/// The guest is gone, as is a runc exec process when its container stops:
/// report a `SIGKILL`.
const GUEST_GONE: u8 = 128 + libc::SIGKILL as u8;

enum Ready {
    Message,
    Signal,
    Input,
}

/// Outbound relay state towards the guest agent.
#[derive(Clone, Copy, PartialEq, Eq)]
enum RelayState {
    /// Forwarding both stdin and host signals to the guest agent.
    Active,
    /// Stdin reached EOF (`InputClosed` sent); still forwarding host signals.
    InputClosed,
    /// Agent closed its side; only draining remaining inbound agent messages.
    AgentClosed,
}

impl Session {
    async fn start(state: &Path, process: &Path, socket: Option<&Path>) -> io::Result<Self> {
        let request = exec_request(process)?;
        let connection = match member::Owner::load(state)? {
            Some(owner) => {
                let connection = nonblocking(owner.connect(state)?)?;
                let id = state.file_name().unwrap().to_str().unwrap();
                send(&connection, Message::Target(id)).await?;
                connection
            }
            None => nonblocking(agent::connect(state)?)?,
        };
        Self::handshake(
            connection,
            Message::Request(&request.bytes),
            request.console_size,
            socket,
        )
        .await
    }

    async fn handshake(
        connection: AsyncFdIo,
        first: Message<'_>,
        size: Option<(u16, u16)>,
        socket: Option<&Path>,
    ) -> io::Result<Self> {
        let terminal = match (size, socket) {
            (Some((width, height)), Some(socket)) => {
                let slave = pty::open(socket, width, height)?;
                setsid()?;
                ioctl_tiocsctty(&slave)?;
                Some(slave)
            }
            (Some(_), None) => return Err(error("terminal needs --console-socket")),
            (None, Some(_)) => {
                return Err(error("--console-socket requires process.terminal=true"));
            }
            (None, None) => None,
        };
        let signals = Relay::install()?;
        send(&connection, first).await?;
        let mut record = vec![0; MESSAGE_MAX];
        let length = connection.read(&mut record).await?;
        match Message::decode(&record[..length]) {
            Ok(Message::Started) => Ok(Self {
                connection,
                signals,
                terminal,
            }),
            Ok(Message::Failed(reason)) => Err(io::Error::other(reason.to_owned())),
            _ => Err(error("exec agent closed the connection")),
        }
    }

    async fn relay(self, member: Option<&str>) -> io::Result<u8> {
        let Session {
            connection,
            signals,
            terminal,
        } = self;
        let streams = Streams::open(terminal)?;
        let mut state = RelayState::Active;
        let mut record = vec![0; MESSAGE_MAX];
        let mut data = vec![0; DATA_MAX];
        loop {
            let ready = select! {
                result = connection.readable() => {
                    result?;
                    Ready::Message
                }
                result = signals.readable(), if state != RelayState::AgentClosed => {
                    result?;
                    Ready::Signal
                }
                result = streams.input().readable(), if state == RelayState::Active => {
                    result?;
                    Ready::Input
                }
            };
            match ready {
                Ready::Message => {
                    let length = match connection.try_read(&mut record) {
                        Ok(length) => length,
                        Err(error) if error.kind() == io::ErrorKind::WouldBlock => continue,
                        Err(error) if error.raw_os_error() == Some(libc::ECONNRESET) => 0,
                        Err(error) => return Err(error),
                    };
                    match Message::decode(&record[..length]) {
                        Ok(Message::Stdout(bytes)) => streams.stdout().write_all(bytes).await?,
                        Ok(Message::Stderr(bytes)) => streams.stderr().write_all(bytes).await?,
                        Ok(Message::Oom) => {
                            let id =
                                member.ok_or_else(|| error("unexpected OOM on exec channel"))?;
                            if let Err(e) = containerd::publish_oom(id).await {
                                eprintln!("gflux-runtime: publish member OOM: {e}");
                            }
                        }
                        Ok(Message::Exit(status)) => return Ok(status),
                        Err(_) if length == 0 => return Ok(GUEST_GONE),
                        _ => return Err(error("malformed exec agent record")),
                    }
                }
                Ready::Signal => {
                    let Some(signal) = signals.try_take()? else {
                        continue;
                    };
                    let sent = match streams.terminal_fd() {
                        Some(terminal) if signal == libc::SIGWINCH => {
                            let size = tcgetwinsize(terminal)?;
                            relay_send(
                                &connection,
                                Message::Resize {
                                    width: size.ws_col,
                                    height: size.ws_row,
                                },
                            )
                            .await?
                        }
                        _ => relay_send(&connection, Message::Signal(signal as u8)).await?,
                    };
                    if !sent {
                        state = RelayState::AgentClosed;
                    }
                }
                Ready::Input => {
                    let length = match streams.input().try_read(&mut data) {
                        Ok(length) => length,
                        Err(error) if error.kind() == io::ErrorKind::WouldBlock => continue,
                        Err(error) if error.raw_os_error() == Some(libc::EIO) => 0,
                        Err(error) => return Err(error),
                    };
                    let message = if length != 0 {
                        Message::Input(&data[..length])
                    } else {
                        state = RelayState::InputClosed;
                        Message::InputClosed
                    };
                    if !relay_send(&connection, message).await? {
                        state = RelayState::AgentClosed;
                    }
                }
            }
        }
    }
}

/// Relay the member init's streams, signals and final status for the OCI shim.
pub(super) async fn member(
    channel: OwnedFd,
    id: &str,
    size: Option<(u16, u16)>,
    socket: Option<&Path>,
) -> io::Result<u8> {
    Session::handshake(nonblocking(channel)?, Message::Member(id), size, socket)
        .await?
        .relay(Some(id))
        .await
}

struct RestoreFlags(Vec<(OwnedFd, OFlags)>);

impl Drop for RestoreFlags {
    fn drop(&mut self) {
        for (fd, flags) in &self.0 {
            let _ = fcntl_setfl(fd, *flags);
        }
    }
}

enum Streams {
    /// Single PTY slave shared by stdin, stdout, stderr and TIOCGWINSZ.
    Terminal(AsyncFdIo),
    Pipes {
        input: AsyncFdIo,
        stdout: AsyncFdIo,
        stderr: AsyncFdIo,
        // Declared last so AsyncFdIo registrations drop before restoring flags.
        _restore: RestoreFlags,
    },
}

impl Streams {
    fn open(terminal: Option<OwnedFd>) -> io::Result<Self> {
        match terminal {
            Some(fd) => Ok(Self::Terminal(nonblocking(fd)?)),
            None => Self::open_pipes([
                io::stdin().as_fd(),
                io::stdout().as_fd(),
                io::stderr().as_fd(),
            ]),
        }
    }

    fn open_pipes(raw: [BorrowedFd<'_>; 3]) -> io::Result<Self> {
        // Snapshot every descriptor's flags before mutating any of them so
        // aliased descriptors (e.g. a shared tty or 2>&1) restore cleanly.
        let mut originals = Vec::with_capacity(3);
        for fd in raw {
            originals.push(fcntl_getfl(fd)?);
        }
        let mut restore = RestoreFlags(Vec::new());
        let mut opened = Vec::with_capacity(3);
        for (fd, flags) in raw.into_iter().zip(originals) {
            let owned = fd.try_clone_to_owned()?;
            if !flags.contains(OFlags::NONBLOCK) {
                restore.0.push((owned.try_clone()?, flags));
                fcntl_setfl(&owned, flags | OFlags::NONBLOCK)?;
            }
            opened.push(AsyncFdIo::new(owned)?);
        }
        let mut iter = opened.into_iter();
        Ok(Self::Pipes {
            input: iter.next().unwrap(),
            stdout: iter.next().unwrap(),
            stderr: iter.next().unwrap(),
            _restore: restore,
        })
    }

    fn input(&self) -> &AsyncFdIo {
        match self {
            Self::Terminal(term) => term,
            Self::Pipes { input, .. } => input,
        }
    }

    fn stdout(&self) -> &AsyncFdIo {
        match self {
            Self::Terminal(term) => term,
            Self::Pipes { stdout, .. } => stdout,
        }
    }

    fn stderr(&self) -> &AsyncFdIo {
        match self {
            Self::Terminal(term) => term,
            Self::Pipes { stderr, .. } => stderr,
        }
    }

    fn terminal_fd(&self) -> Option<BorrowedFd<'_>> {
        match self {
            Self::Terminal(term) => Some(term.as_fd()),
            Self::Pipes { .. } => None,
        }
    }
}

fn nonblocking(fd: OwnedFd) -> io::Result<AsyncFdIo> {
    let flags = fcntl_getfl(&fd)?;
    fcntl_setfl(&fd, flags | OFlags::NONBLOCK)?;
    AsyncFdIo::new(fd)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exit_code_maps_signal_termination_to_128_plus_signal() {
        assert_eq!(exit_code(ExitStatus::from_raw(7 << 8)), 7);
        assert_eq!(
            exit_code(ExitStatus::from_raw(libc::SIGTERM)),
            128 + libc::SIGTERM as u8
        );
        assert_eq!(
            exit_code(ExitStatus::from_raw(libc::SIGKILL)),
            128 + libc::SIGKILL as u8
        );
    }

    #[test]
    fn pipe_streams_restore_nonblock_flags_including_aliased_fds() {
        let rt = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap();
        rt.block_on(async {
            let (read_end, write_end) = pipe_with(PipeFlags::CLOEXEC).unwrap();
            let (nb_read, _nb_write) = pipe_with(PipeFlags::CLOEXEC | PipeFlags::NONBLOCK).unwrap();
            assert!(!fcntl_getfl(&read_end).unwrap().contains(OFlags::NONBLOCK));
            assert!(!fcntl_getfl(&write_end).unwrap().contains(OFlags::NONBLOCK));
            assert!(fcntl_getfl(&nb_read).unwrap().contains(OFlags::NONBLOCK));

            {
                let _streams =
                    Streams::open_pipes([nb_read.as_fd(), write_end.as_fd(), write_end.as_fd()])
                        .unwrap();
                assert!(fcntl_getfl(&write_end).unwrap().contains(OFlags::NONBLOCK));
            }
            assert!(!fcntl_getfl(&write_end).unwrap().contains(OFlags::NONBLOCK));
            assert!(fcntl_getfl(&nb_read).unwrap().contains(OFlags::NONBLOCK));

            {
                let _streams =
                    Streams::open_pipes([read_end.as_fd(), write_end.as_fd(), write_end.as_fd()])
                        .unwrap();
                assert!(fcntl_getfl(&read_end).unwrap().contains(OFlags::NONBLOCK));
                assert!(fcntl_getfl(&write_end).unwrap().contains(OFlags::NONBLOCK));
            }
            assert!(!fcntl_getfl(&read_end).unwrap().contains(OFlags::NONBLOCK));
            assert!(!fcntl_getfl(&write_end).unwrap().contains(OFlags::NONBLOCK));
        });
    }
}
