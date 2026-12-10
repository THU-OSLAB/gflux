//! `runtime exec`: one more process in a running container, created by the
//! guest exec agent. A proxy process stands in for it on the host, as the runc
//! exec process does for the shim: its PID goes to the pid file, it relays
//! stdio, signals and window size, and it exits with the guest process's
//! status. The shim reaps it and signals it directly for `kill --exec`.
use super::signal::Relay;
use super::state::error;
use crate::launch::linux::agent;
use crate::platform::console::pty;
use gflux_abi::linux::agent::{DATA_MAX, MESSAGE_MAX, Message};
use rustix::event::{PollFd, PollFlags};
use rustix::io::Errno;
use rustix::termios::tcgetwinsize;
use std::env;
use std::fs::{File, OpenOptions};
use std::io::{self, Read, Write};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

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
pub(super) fn exec(state: &Path, options: &ExecOptions, guard: File) -> io::Result<u8> {
    let (report, report_end) = rustix::pipe::pipe_with(rustix::pipe::PipeFlags::CLOEXEC)?;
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
            rustix::io::fcntl_setfd(BorrowedFd::borrow_raw(fd), rustix::io::FdFlags::empty())?;
            Ok(())
        });
    }
    let mut proxy = command.spawn()?;
    drop(command);
    drop(report_end);
    let mut reply = Vec::new();
    File::from(report).read_to_end(&mut reply)?;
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
            "{}",
            proxy.id()
        )?;
    }
    // The proxy is attached to this generation. Release the state lock before
    // waiting so other lifecycle commands can signal or stop the workload.
    drop(guard);
    if options.detach {
        return Ok(0);
    }
    Ok(proxy.wait()?.code().unwrap_or(1) as u8)
}

/// The proxy: `runtime __exec STATE PROCESS REPORT_FD [CONSOLE_SOCKET]`.
/// It reports one byte 0 on REPORT_FD once the guest process runs, or the
/// failure text, then relays until the guest process exits.
pub(super) fn proxy(args: Vec<String>) -> io::Result<u8> {
    let [state, process, report, socket @ ..] = args.as_slice() else {
        return Err(error("malformed exec proxy arguments"));
    };
    let report: i32 = report
        .parse()
        .map_err(|_| error("malformed report descriptor"))?;
    // SAFETY: the runtime passed this inherited descriptor to this process alone.
    let mut report = unsafe { File::from_raw_fd(report) };
    match Session::start(Path::new(state), Path::new(process), socket.first()) {
        Ok(session) => {
            report.write_all(&[0])?;
            drop(report);
            session.relay(None)
        }
        Err(reason) => {
            report.write_all(reason.to_string().as_bytes())?;
            Ok(1)
        }
    }
}

struct Session {
    connection: OwnedFd,
    signals: Relay,
    /// The host terminal slave when the process has a terminal; the shim
    /// holds the master.
    terminal: Option<OwnedFd>,
}

fn send(connection: &OwnedFd, message: Message<'_>) -> io::Result<()> {
    rustix::io::write(connection, &message.encode())?;
    Ok(())
}

/// Send while relaying; false when the agent closed the connection, whose
/// last records may still be waiting to be read.
fn relay_send(connection: &OwnedFd, message: Message<'_>) -> io::Result<bool> {
    match send(connection, message) {
        Err(error) if matches!(error.raw_os_error(), Some(libc::EPIPE | libc::ECONNRESET)) => {
            Ok(false)
        }
        other => other.map(|()| true),
    }
}

/// The guest is gone, as is a runc exec process when its container stops:
/// report a SIGKILL.
const GUEST_GONE: u8 = 128 + libc::SIGKILL as u8;

impl Session {
    fn start(state: &Path, process: &Path, socket: Option<&String>) -> io::Result<Self> {
        let request = crate::oci::exec_request(process)?;
        let channel = if let Some(owner) = super::member::Owner::load(state)? {
            let channel = owner.connect(state)?;
            send(
                &channel,
                Message::Target(state.file_name().unwrap().to_str().unwrap()),
            )?;
            channel
        } else {
            agent::connect(state)?
        };
        Self::open(
            channel,
            Message::Request(&request.bytes),
            request.terminal,
            request.console_size,
            socket.map(Path::new),
        )
    }

    fn open(
        connection: OwnedFd,
        first: Message<'_>,
        tty: bool,
        size: (u16, u16),
        socket: Option<&Path>,
    ) -> io::Result<Self> {
        let terminal = if tty {
            let socket = socket.ok_or_else(|| error("terminal needs --console-socket"))?;
            let slave = pty::open(socket, size.0, size.1)?;
            rustix::process::setsid()?;
            rustix::process::ioctl_tiocsctty(&slave)?;
            Some(slave)
        } else {
            None
        };
        let signals = Relay::install()?;
        send(&connection, first)?;
        let mut record = vec![0; MESSAGE_MAX];
        let length = rustix::io::read(&connection, &mut record)?;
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

    fn relay(self, member: Option<&str>) -> io::Result<u8> {
        let stream =
            |fd: BorrowedFd<'_>| -> io::Result<File> { Ok(File::from(fd.try_clone_to_owned()?)) };
        let (mut input, mut stdout, mut stderr) = match &self.terminal {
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
        let mut record = vec![0; MESSAGE_MAX];
        let mut data = vec![0; DATA_MAX];
        let mut writable = true;
        loop {
            let mut descriptors = vec![
                PollFd::new(&self.connection, PollFlags::IN),
                PollFd::new(&self.signals, PollFlags::IN),
            ];
            if input_open {
                descriptors.push(PollFd::new(&input, PollFlags::IN));
            }
            rustix::event::poll(&mut descriptors, None)?;
            let ready: Vec<bool> = descriptors
                .iter()
                .map(|descriptor| !descriptor.revents().is_empty())
                .collect();
            drop(descriptors);
            if ready[0] {
                let length = match rustix::io::read(&self.connection, &mut record) {
                    Ok(length) => length,
                    Err(Errno::CONNRESET) => 0,
                    Err(error) => return Err(error.into()),
                };
                match Message::decode(&record[..length]) {
                    Ok(Message::Stdout(bytes)) => stdout.write_all(bytes)?,
                    Ok(Message::Stderr(bytes)) => stderr.write_all(bytes)?,
                    Ok(Message::Oom) => {
                        let id = member.ok_or_else(|| error("unexpected OOM on exec channel"))?;
                        if let Err(e) = super::containerd::publish_oom(id) {
                            eprintln!("gflux-runtime: publish member OOM: {e}");
                        }
                    }
                    Ok(Message::Exit(status)) => return Ok(status),
                    Err(_) if length == 0 => return Ok(GUEST_GONE),
                    _ => return Err(error("malformed exec agent record")),
                }
            }
            let mut sent = writable;
            if ready[1] {
                let signal = self.signals.take()?;
                sent = sent
                    && match &self.terminal {
                        Some(terminal) if signal == libc::SIGWINCH => {
                            let size = tcgetwinsize(terminal)?;
                            relay_send(
                                &self.connection,
                                Message::Resize {
                                    width: size.ws_col,
                                    height: size.ws_row,
                                },
                            )?
                        }
                        _ => relay_send(&self.connection, Message::Signal(signal as u8))?,
                    };
            }
            if sent && input_open && ready[2] {
                sent = match input.read(&mut data) {
                    Ok(length) if length > 0 => {
                        relay_send(&self.connection, Message::Input(&data[..length]))?
                    }
                    // A terminal slave reads EIO once the shim closed the master.
                    Ok(_) => {
                        input_open = false;
                        relay_send(&self.connection, Message::InputClosed)?
                    }
                    Err(error) if error.raw_os_error() == Some(libc::EIO) => {
                        input_open = false;
                        relay_send(&self.connection, Message::InputClosed)?
                    }
                    Err(error) => return Err(error),
                };
            }
            if !sent {
                writable = false;
                input_open = false;
            }
        }
    }
}

/// Relay the member init's streams, signals and final status for the OCI shim.
pub(super) fn member(
    channel: OwnedFd,
    id: &str,
    tty: bool,
    size: (u16, u16),
    socket: Option<&Path>,
) -> io::Result<u8> {
    Session::open(channel, Message::Member(id), tty, size, socket)?.relay(Some(id))
}
