//! Stdio assembly: host streams, private pipes and the start-gate socket.
use gflux_abi::launch::{self, Launch};
use rustix::pipe::{PipeFlags, pipe_with};
use rustix::termios::OptionalActions;
use std::io;
use std::os::fd::{AsFd, BorrowedFd, OwnedFd};

pub struct Pipes([[Option<OwnedFd>; 2]; 3]);

impl Pipes {
    fn empty() -> Self {
        Self([[None, None], [None, None], [None, None]])
    }

    fn new() -> io::Result<Self> {
        let mut pipes = Self::empty();
        for pair in &mut pipes.0 {
            let (read, write) = pipe_with(PipeFlags::CLOEXEC)
                .map_err(|error| io::Error::other(format!("pipe: {error}")))?;
            *pair = [Some(read), Some(write)];
        }
        Ok(pipes)
    }
}

fn stdio_error(error: rustix::io::Errno) -> io::Error {
    io::Error::other(format!("application stdio: {error}"))
}

/// Create the gate pair as owned descriptors so every early return closes it.
fn handshake_pair(wait: bool) -> io::Result<[OwnedFd; 2]> {
    let (first, second) = if wait {
        rustix::net::socketpair(
            rustix::net::AddressFamily::UNIX,
            rustix::net::SocketType::STREAM,
            rustix::net::SocketFlags::CLOEXEC,
            None,
        )
        .map_err(|error| io::Error::other(format!("start handshake: {error}")))?
    } else {
        pipe_with(PipeFlags::CLOEXEC).map_err(|error| io::Error::other(format!("pipe: {error}")))?
    };
    Ok([first, second])
}

/// Everything the trusted init holds for the application's stdio and start gate.
pub struct Console {
    handshake: [Option<OwnedFd>; 2],
    pipes: Pipes,
    terminal: bool,
}

impl Console {
    pub fn prepare(config: &Launch) -> io::Result<Self> {
        let handshake = handshake_pair(config.flags & launch::WAIT_FOR_START != 0)?.map(Some);
        let terminal = config.flags & launch::TERMINAL != 0;
        if !terminal && rustix::termios::isatty(std::io::stdin()) {
            let mut attributes = rustix::termios::tcgetattr(std::io::stdin())
                .map_err(|error| io::Error::other(format!("bootstrap tty attributes: {error}")))?;
            attributes.make_raw();
            rustix::termios::tcsetattr(std::io::stdin(), OptionalActions::Now, &attributes)
                .map_err(|error| io::Error::other(format!("bootstrap byte streams: {error}")))?;
        }
        let pipes = if terminal {
            Pipes::empty()
        } else {
            Pipes::new()?
        };
        Ok(Self {
            handshake,
            pipes,
            terminal,
        })
    }

    pub fn terminal(&self) -> bool {
        self.terminal
    }

    pub fn pipes_mut(&mut self) -> &mut [[Option<OwnedFd>; 2]; 3] {
        &mut self.pipes.0
    }

    /// Descriptor the child writes to acknowledge setup.
    pub fn handshake_write(&self) -> Option<BorrowedFd<'_>> {
        self.handshake[1].as_ref().map(AsFd::as_fd)
    }

    /// Take the gate's read end so dropping the owner closes it on every path.
    pub fn take_handshake_read(&mut self) -> io::Result<OwnedFd> {
        self.handshake[0]
            .take()
            .ok_or_else(|| io::Error::other("handshake read end was already released"))
    }

    /// Install the descriptors the application receives as stdin, stdout and stderr.
    pub fn dup_child_descriptors(&self) -> io::Result<()> {
        if self.terminal {
            // Linux installed the guest terminal files at bootstrap. Keep their
            // distinct read and write modes when handing them to the workload.
            rustix::stdio::dup2_stdin(std::io::stdin()).map_err(stdio_error)?;
            rustix::stdio::dup2_stdout(std::io::stdout()).map_err(stdio_error)?;
            rustix::stdio::dup2_stderr(std::io::stderr()).map_err(stdio_error)?;
        } else {
            let input = self.pipes.0[0][0]
                .as_ref()
                .ok_or_else(|| io::Error::other("application stdio: closed input"))?;
            let output = self.pipes.0[1][1]
                .as_ref()
                .ok_or_else(|| io::Error::other("application stdio: closed output"))?;
            let error = self.pipes.0[2][1]
                .as_ref()
                .ok_or_else(|| io::Error::other("application stdio: closed error"))?;
            rustix::stdio::dup2_stdin(input).map_err(stdio_error)?;
            rustix::stdio::dup2_stdout(output).map_err(stdio_error)?;
            rustix::stdio::dup2_stderr(error).map_err(stdio_error)?;
        }
        Ok(())
    }

    /// Drop the gate's read end in the child; it only acknowledges exec.
    pub fn close_child_read_end(&mut self) {
        self.handshake[0] = None;
    }

    /// Drop the gate's write end and the child's pipe ends in the parent.
    pub fn close_child_ends(&mut self) {
        self.handshake[1] = None;
        if !self.terminal {
            for (stream, end) in [(0, 0), (1, 1), (2, 1)] {
                self.pipes.0[stream][end] = None;
            }
        }
    }
}
