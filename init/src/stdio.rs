//! Stdio assembly: host streams, private pipes and the start-gate socket.
use crate::host::Host;
use crate::syscall::{self, check};
use crate::transport;
use gflux_abi::launch::{self, Launch};
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};

pub struct Pipes([[i32; 2]; 3]);

impl Pipes {
    fn empty() -> Self {
        Self([[-1; 2]; 3])
    }

    fn new() -> io::Result<Self> {
        let mut pipes = Self::empty();
        for pair in &mut pipes.0 {
            *pair = pipe()?;
        }
        Ok(pipes)
    }

    pub fn pair(&self, stream: usize) -> [i32; 2] {
        self.0[stream]
    }
}

impl Drop for Pipes {
    fn drop(&mut self) {
        for pair in &mut self.0 {
            for fd in pair {
                syscall::close(fd);
            }
        }
    }
}

fn pipe() -> io::Result<[i32; 2]> {
    let mut pair = [-1; 2];
    check(
        unsafe { libc::pipe2(pair.as_mut_ptr(), libc::O_CLOEXEC) } as _,
        "pipe",
    )?;
    Ok(pair)
}

/// Create the gate pair as owned descriptors so every early return closes it.
fn handshake_pair(wait: bool) -> io::Result<[OwnedFd; 2]> {
    let mut pair = [-1; 2];
    let (result, operation) = if wait {
        (
            unsafe {
                libc::socketpair(
                    libc::AF_UNIX,
                    libc::SOCK_STREAM | libc::SOCK_CLOEXEC,
                    0,
                    pair.as_mut_ptr(),
                )
            },
            "start handshake",
        )
    } else {
        (
            unsafe { libc::pipe2(pair.as_mut_ptr(), libc::O_CLOEXEC) },
            "pipe",
        )
    };
    check(result as _, operation)?;
    // SAFETY: both descriptors were just created and are owned by the Console.
    Ok(pair.map(|fd| unsafe { OwnedFd::from_raw_fd(fd) }))
}

/// Everything the trusted init holds for the application's stdio and start gate.
pub struct Console {
    handshake: [Option<OwnedFd>; 2],
    pipes: Pipes,
    terminal: bool,
    tty: Option<OwnedFd>,
    ports: Vec<OwnedFd>,
}

impl Console {
    pub fn prepare(config: &Launch, mode: Host) -> io::Result<Self> {
        let handshake = handshake_pair(config.flags & launch::WAIT_FOR_START != 0)?.map(Some);
        let terminal = config.flags & launch::TERMINAL != 0;
        let ports = if mode == Host::Uos {
            if terminal {
                transport::ports(&["gflux.terminal"], 0xa7)
                    .map_err(|error| io::Error::other(format!("terminal ports: {error}")))?
            } else {
                transport::ports(&["gflux.stdin", "gflux.stdout", "gflux.stderr"], 0xa6)
                    .map_err(|error| io::Error::other(format!("stdio ports: {error}")))?
            }
        } else {
            Vec::new()
        };
        if mode == Host::Linux && !terminal && unsafe { libc::isatty(0) } == 1 {
            let mut attributes = unsafe { std::mem::zeroed() };
            check(
                unsafe { libc::tcgetattr(0, &mut attributes) } as _,
                "bootstrap tty attributes",
            )?;
            unsafe {
                libc::cfmakeraw(&mut attributes);
            }
            check(
                unsafe { libc::tcsetattr(0, libc::TCSANOW, &attributes) } as _,
                "bootstrap byte streams",
            )?;
        }
        let tty = if terminal && mode == Host::Uos {
            Some(transport::terminal_device()?)
        } else {
            None
        };
        let pipes = if terminal {
            Pipes::empty()
        } else {
            Pipes::new()?
        };
        Ok(Self {
            handshake,
            pipes,
            terminal,
            tty,
            ports,
        })
    }

    pub fn terminal(&self) -> bool {
        self.terminal
    }

    pub fn tty(&self) -> Option<i32> {
        self.tty.as_ref().map(AsRawFd::as_raw_fd)
    }

    pub fn ports(&self) -> &[OwnedFd] {
        &self.ports
    }

    pub fn tty_ref(&self) -> Option<&OwnedFd> {
        self.tty.as_ref()
    }

    pub fn pipes_mut(&mut self) -> &mut [[i32; 2]; 3] {
        &mut self.pipes.0
    }

    /// Borrow the uos port and pipe sets together for the stream pump.
    pub fn stream_parts(&mut self) -> (&[OwnedFd], &mut [[i32; 2]; 3]) {
        (&self.ports, &mut self.pipes.0)
    }

    /// Descriptor the child writes to acknowledge setup.
    pub fn handshake_write(&self) -> Option<i32> {
        self.handshake[1].as_ref().map(AsRawFd::as_raw_fd)
    }

    /// Take the gate's read end so dropping the owner closes it on every path.
    pub fn take_handshake_read(&mut self) -> io::Result<OwnedFd> {
        self.handshake[0]
            .take()
            .ok_or_else(|| io::Error::other("handshake read end was already released"))
    }

    /// Descriptors the application receives as stdin, stdout and stderr.
    pub fn child_descriptors(&self) -> [i32; 3] {
        if let Some(tty) = self.tty() {
            [tty; 3]
        } else if self.terminal {
            // Linux installed the guest terminal files at bootstrap. Keep their
            // distinct read and write modes when handing them to the workload.
            [0, 1, 2]
        } else {
            [
                self.pipes.pair(0)[0],
                self.pipes.pair(1)[1],
                self.pipes.pair(2)[1],
            ]
        }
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
                syscall::close(&mut self.pipes.0[stream][end]);
            }
        }
    }
}
