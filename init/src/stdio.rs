//! Stdio assembly: host streams, private pipes, terminal sizing, and start-gate socket.
use gflux_abi::launch::{self, Launch};
use rustix::pipe::{PipeFlags, pipe_with};
use rustix::termios::{OptionalActions, Winsize, tcsetwinsize};
use std::io;
use std::os::fd::{AsFd, OwnedFd};

fn stdio_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("application stdio: {error}"))
}

/// Return the init and workload ends of the three unidirectional pipes
/// (`[stdin_w, stdout_r, stderr_r]`, `[stdin_r, stdout_w, stderr_w]`).
pub(super) fn pipe_ends() -> io::Result<([OwnedFd; 3], [OwnedFd; 3])> {
    let pipe = || pipe_with(PipeFlags::CLOEXEC).map_err(stdio_error);
    let (stdin, input) = pipe()?;
    let (output, stdout) = pipe()?;
    let (error, stderr) = pipe()?;
    Ok(([input, output, error], [stdin, stdout, stderr]))
}

/// Replace a terminal descriptor's window size (`TIOCSWINSZ`).
pub(crate) fn set_terminal_size(fd: impl AsFd, width: u16, height: u16) -> io::Result<()> {
    let size = Winsize {
        ws_col: width,
        ws_row: height,
        ws_xpixel: 0,
        ws_ypixel: 0,
    };
    tcsetwinsize(fd, size).map_err(|error| io::Error::other(format!("console size: {error}")))
}

/// Workload stdio transport mode paired with a [`Console`] endpoint.
pub enum ConsoleIo {
    /// Inherited terminal: the child acquires fd 0 as its controlling tty.
    Terminal,
    /// Three private pipes in stdin, stdout, stderr order relayed by init.
    Pipes([OwnedFd; 3]),
}

/// One endpoint of the init/workload start gate and its stdio transport mode.
pub struct Console {
    pub handshake: OwnedFd,
    pub io: ConsoleIo,
}

impl Console {
    /// Return the `(init, workload)` endpoints. Each side must drop its peer
    /// after fork so EOF still signals exec and end of input.
    pub fn prepare(config: &Launch) -> io::Result<(Self, Self)> {
        let (init_handshake, child_handshake) = if config.flags & launch::WAIT_FOR_START != 0 {
            rustix::net::socketpair(
                rustix::net::AddressFamily::UNIX,
                rustix::net::SocketType::STREAM,
                rustix::net::SocketFlags::CLOEXEC,
                None,
            )
        } else {
            pipe_with(PipeFlags::CLOEXEC)
        }
        .map_err(|error| io::Error::other(format!("start handshake: {error}")))?;

        if config.flags & launch::TERMINAL != 0 {
            return Ok((
                Self {
                    handshake: init_handshake,
                    io: ConsoleIo::Terminal,
                },
                Self {
                    handshake: child_handshake,
                    io: ConsoleIo::Terminal,
                },
            ));
        }
        if rustix::termios::isatty(std::io::stdin()) {
            let mut attributes = rustix::termios::tcgetattr(std::io::stdin())
                .map_err(|error| io::Error::other(format!("bootstrap tty attributes: {error}")))?;
            attributes.make_raw();
            rustix::termios::tcsetattr(std::io::stdin(), OptionalActions::Now, &attributes)
                .map_err(|error| io::Error::other(format!("bootstrap byte streams: {error}")))?;
        }
        let (parent_fds, child_fds) = pipe_ends()?;
        Ok((
            Self {
                handshake: init_handshake,
                io: ConsoleIo::Pipes(parent_fds),
            },
            Self {
                handshake: child_handshake,
                io: ConsoleIo::Pipes(child_fds),
            },
        ))
    }

    /// Install the descriptors the application receives as stdin, stdout and stderr.
    pub fn dup_child_descriptors(&self) -> io::Result<()> {
        if let ConsoleIo::Pipes([stdin, stdout, stderr]) = &self.io {
            rustix::stdio::dup2_stdin(stdin).map_err(stdio_error)?;
            rustix::stdio::dup2_stdout(stdout).map_err(stdio_error)?;
            rustix::stdio::dup2_stderr(stderr).map_err(stdio_error)?;
        }
        Ok(())
    }
}
