//! `runtime exec`: one more process in a running container, created by the
//! guest exec agent. A proxy process stands in for it on the host, as the runc
//! exec process does for the shim: its PID goes to the pid file, it relays
//! stdio, signals and window size, and it exits with the guest process's
//! status. The shim reaps it and signals it directly for `kill --exec`.
use std::env;
use std::fs::{File, OpenOptions};
use std::io::{self, Write};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};

use gflux_abi::linux::agent::{DATA_MAX, MESSAGE_MAX, Message};
use platform::console::pty;
use platform::fd::AsyncFdIo;
use rustix::fs::{OFlags, fcntl_getfl, fcntl_setfl};
use rustix::io::{FdFlags, fcntl_setfd};
use rustix::pipe::{PipeFlags, pipe_with};
use rustix::process::{ioctl_tiocsctty, setsid};
use rustix::termios::tcgetwinsize;
use tokio::process::Command;
use tokio::select;

use crate::launch::linux::agent;
use crate::oci::exec_request;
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
    let fd = report_end.as_raw_fd();
    // SAFETY: fcntl is async-signal-safe and report_end outlives spawn.
    unsafe {
        command.pre_exec(move || {
            fcntl_setfd(BorrowedFd::borrow_raw(fd), FdFlags::empty())?;
            Ok(())
        });
    }
    // For --detach the shim is the subreaper. Tokio's Child::drop calls
    // try_wait and can consume a short-lived proxy's exit status before
    // reparenting. A std Child leaves that status for the shim.
    let (pid, proxy) = if options.detach {
        let child = command.as_std_mut().spawn()?;
        (child.id(), None)
    } else {
        let child = command.spawn()?;
        (child.id().expect("newly spawned exec proxy"), Some(child))
    };
    drop(command);
    drop(report_end);
    set_nonblocking(&report)?;
    let report = AsyncFdIo::new(report)?;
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
        write!(
            OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(path)?,
            "{pid}"
        )?;
    }
    // The proxy is attached to this generation. Release the state lock before
    // waiting so other lifecycle commands can signal or stop the workload.
    drop(guard);
    match proxy {
        Some(mut child) => Ok(child.wait().await?.code().unwrap_or(1) as u8),
        None => Ok(0),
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
    match Session::start(Path::new(state), Path::new(process), socket.first()).await {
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
/// report a SIGKILL.
const GUEST_GONE: u8 = 128 + libc::SIGKILL as u8;

enum Ready {
    Message,
    Signal,
    Input,
}

impl Session {
    async fn start(state: &Path, process: &Path, socket: Option<&String>) -> io::Result<Self> {
        let request = exec_request(process)?;
        let connection = match member::Owner::load(state)? {
            Some(owner) => {
                let fd = owner.connect(state)?;
                set_nonblocking(&fd)?;
                let connection = AsyncFdIo::new(fd)?;
                send(
                    &connection,
                    Message::Target(state.file_name().unwrap().to_str().unwrap()),
                )
                .await?;
                connection
            }
            None => {
                let fd = agent::connect(state)?;
                set_nonblocking(&fd)?;
                AsyncFdIo::new(fd)?
            }
        };
        Self::handshake(
            connection,
            Message::Request(&request.bytes),
            request.terminal,
            request.console_size,
            socket.map(Path::new),
        )
        .await
    }

    async fn open(
        connection: OwnedFd,
        first: Message<'_>,
        tty: bool,
        size: (u16, u16),
        socket: Option<&Path>,
    ) -> io::Result<Self> {
        set_nonblocking(&connection)?;
        Self::handshake(AsyncFdIo::new(connection)?, first, tty, size, socket).await
    }

    async fn handshake(
        connection: AsyncFdIo,
        first: Message<'_>,
        tty: bool,
        size: (u16, u16),
        socket: Option<&Path>,
    ) -> io::Result<Self> {
        let terminal = if tty {
            let socket = socket.ok_or_else(|| error("terminal needs --console-socket"))?;
            let slave = pty::open(socket, size.0, size.1)?;
            setsid()?;
            ioctl_tiocsctty(&slave)?;
            Some(slave)
        } else {
            None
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
        let stream = |fd: BorrowedFd<'_>| -> io::Result<AsyncFdIo> {
            let owned = fd.try_clone_to_owned()?;
            set_nonblocking(&owned)?;
            AsyncFdIo::new(owned)
        };
        let (input, stdout, stderr) = match &terminal {
            Some(terminal) => (
                stream(terminal.as_fd())?,
                stream(terminal.as_fd())?,
                stream(terminal.as_fd())?,
            ),
            None => (
                stream(io::stdin().as_fd())?,
                stream(io::stdout().as_fd())?,
                stream(io::stderr().as_fd())?,
            ),
        };
        let mut input_open = true;
        let mut writable = true;
        let mut record = vec![0; MESSAGE_MAX];
        let mut data = vec![0; DATA_MAX];
        loop {
            let ready = select! {
                result = connection.readable() => {
                    result?;
                    Ready::Message
                }
                result = signals.readable(), if writable => {
                    result?;
                    Ready::Signal
                }
                result = input.readable(), if input_open && writable => {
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
                        Ok(Message::Stdout(bytes)) => stdout.write_all(bytes).await?,
                        Ok(Message::Stderr(bytes)) => stderr.write_all(bytes).await?,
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
                    let sent = match &terminal {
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
                        writable = false;
                        input_open = false;
                    }
                }
                Ready::Input => {
                    let sent = match input.try_read(&mut data) {
                        Ok(0) => {
                            input_open = false;
                            relay_send(&connection, Message::InputClosed).await?
                        }
                        Ok(length) => {
                            relay_send(&connection, Message::Input(&data[..length])).await?
                        }
                        Err(error) if error.kind() == io::ErrorKind::WouldBlock => continue,
                        Err(error) if error.raw_os_error() == Some(libc::EIO) => {
                            input_open = false;
                            relay_send(&connection, Message::InputClosed).await?
                        }
                        Err(error) => return Err(error),
                    };
                    if !sent {
                        writable = false;
                        input_open = false;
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
    tty: bool,
    size: (u16, u16),
    socket: Option<&Path>,
) -> io::Result<u8> {
    Session::open(channel, Message::Member(id), tty, size, socket)
        .await?
        .relay(Some(id))
        .await
}

fn set_nonblocking(fd: &impl AsFd) -> io::Result<()> {
    let flags = fcntl_getfl(fd)?;
    fcntl_setfl(fd, flags | OFlags::NONBLOCK)?;
    Ok(())
}
