//! Stdio assembly: host streams, private pipes and the start-gate socket.
use gflux_abi::launch::{self, Launch};
use rustix::pipe::{PipeFlags, pipe_with};
use rustix::termios::OptionalActions;
use std::io;
use std::os::fd::OwnedFd;

fn stdio_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("application stdio: {error}"))
}

/// Return the init and workload ends of the three unidirectional pipes.
pub(super) fn pipe_ends() -> io::Result<([OwnedFd; 3], [OwnedFd; 3])> {
    let pipe = || pipe_with(PipeFlags::CLOEXEC).map_err(stdio_error);
    let (stdin, input) = pipe()?;
    let (output, stdout) = pipe()?;
    let (error, stderr) = pipe()?;
    Ok(([input, output, error], [stdin, stdout, stderr]))
}

/// Each process keeps one side of the start gate and, in pipe mode, one
/// descriptor per stream in stdin, stdout, stderr order.
pub struct Console {
    pub handshake: OwnedFd,
    pub pipes: Option<[OwnedFd; 3]>,
}

impl Console {
    /// Return the init and workload endpoints. Each side must drop its peer
    /// after fork so EOF still signals exec and end of input.
    pub fn prepare(config: &Launch) -> io::Result<(Self, Self)> {
        let (init, child) = if config.flags & launch::WAIT_FOR_START != 0 {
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

        let mut init = Self {
            handshake: init,
            pipes: None,
        };
        let mut child = Self {
            handshake: child,
            pipes: None,
        };
        if config.flags & launch::TERMINAL != 0 {
            return Ok((init, child));
        }
        if rustix::termios::isatty(std::io::stdin()) {
            let mut attributes = rustix::termios::tcgetattr(std::io::stdin())
                .map_err(|error| io::Error::other(format!("bootstrap tty attributes: {error}")))?;
            attributes.make_raw();
            rustix::termios::tcsetattr(std::io::stdin(), OptionalActions::Now, &attributes)
                .map_err(|error| io::Error::other(format!("bootstrap byte streams: {error}")))?;
        }
        let (parent_fds, child_fds) = pipe_ends()?;
        init.pipes = Some(parent_fds);
        child.pipes = Some(child_fds);
        Ok((init, child))
    }

    /// Install the descriptors the application receives as stdin, stdout and stderr.
    pub fn dup_child_descriptors(&self) -> io::Result<()> {
        if let Some([stdin, stdout, stderr]) = &self.pipes {
            rustix::stdio::dup2_stdin(stdin).map_err(stdio_error)?;
            rustix::stdio::dup2_stdout(stdout).map_err(stdio_error)?;
            rustix::stdio::dup2_stderr(stderr).map_err(stdio_error)?;
        }
        Ok(())
    }
}
