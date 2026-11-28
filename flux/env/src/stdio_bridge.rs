//! Bounded, binary-safe OCI streams over ordinary virtio-serial ports.
//! EOF acknowledgement is a delivery barrier, not a timer-based drain guess.
use std::collections::VecDeque;
use std::fs::{File, OpenOptions};
use std::io::{self, Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

const CHUNK: usize = 4096;
const HELLO: u8 = 0xa6;
const ACK: u8 = 0xa5;
const CLOSED: u8 = 0xe1;

fn invalid(text: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, text)
}
fn retry(error: &io::Error) -> bool {
    matches!(
        error.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
    )
}

struct Output {
    socket: UnixStream,
    header: [u8; 4],
    header_used: usize,
    bytes: Vec<u8>,
    received: usize,
    sent: usize,
    reply: Option<u8>,
    done: bool,
}

pub struct Bridge {
    listeners: Vec<UnixListener>,
    paths: Vec<PathBuf>,
    input: Option<UnixStream>,
    pending_input: Vec<u8>,
    input_sent: usize,
    input_eof: bool,
    outputs: Vec<Output>,
    flags: [Option<i32>; 3],
    null: File,
    signals: VecDeque<u8>,
}

impl Bridge {
    pub fn new(directory: &Path) -> io::Result<Self> {
        let mut bridge = Self {
            listeners: Vec::new(),
            paths: Vec::new(),
            input: None,
            pending_input: Vec::new(),
            input_sent: 0,
            input_eof: false,
            outputs: Vec::new(),
            flags: [None; 3],
            null: OpenOptions::new()
                .read(true)
                .write(true)
                .open("/dev/null")?,
            signals: VecDeque::new(),
        };
        for index in 0..3 {
            let path = directory.join(format!("stdio-{index}.sock"));
            let listener = UnixListener::bind(&path)?;
            listener.set_nonblocking(true)?;
            bridge.paths.push(path);
            bridge.listeners.push(listener);
        }
        // Snapshot all originals before changing any potentially shared OFD.
        for fd in 0..3 {
            let flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
            if flags < 0 {
                return Err(io::Error::last_os_error());
            }
            bridge.flags[fd as usize] = Some(flags);
        }
        Ok(bridge)
    }

    pub fn qemu_args(&self) -> Vec<String> {
        let mut args = vec![
            "-device".into(),
            "virtio-serial-pci,id=gflux-stdio,disable-legacy=on,max_ports=4,vectors=2".into(),
        ];
        for (index, name) in ["stdin", "stdout", "stderr"].iter().enumerate() {
            args.extend(["-chardev".into(), format!("socket,id=stdio-{index},path={}", self.paths[index].display()),
                "-device".into(), format!("virtserialport,bus=gflux-stdio.0,nr={},chardev=stdio-{index},name=gflux.{name}", index + 1)]);
        }
        args
    }

    pub fn connect(&mut self, child: &mut dyn crate::platform::ManagedProcess) -> io::Result<()> {
        let deadline = Instant::now() + Duration::from_secs(10);
        for index in 0..3 {
            let mut socket = loop {
                crate::platform::process::interrupted()?;
                match self.listeners[index].accept() {
                    Ok((socket, _)) => break socket,
                    Err(error) if retry(&error) => {}
                    Err(error) => return Err(error),
                }
                if child.try_wait()?.is_some() || Instant::now() >= deadline {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "virtio stdio connection failed",
                    ));
                }
                std::thread::sleep(Duration::from_millis(1));
            };
            socket.write_all(&[HELLO])?;
            socket.set_nonblocking(true)?;
            if index == 0 {
                self.input = Some(socket);
            } else {
                self.outputs.push(Output {
                    socket,
                    header: [0; 4],
                    header_used: 0,
                    bytes: Vec::new(),
                    received: 0,
                    sent: 0,
                    reply: None,
                    done: false,
                });
            }
        }
        Ok(())
    }

    fn nonblocking(&self, fd: usize) -> io::Result<()> {
        if let Some(flags) = self.flags[fd]
            && unsafe { libc::fcntl(fd as i32, libc::F_SETFL, flags | libc::O_NONBLOCK) } < 0
        {
            return Err(io::Error::last_os_error());
        }
        Ok(())
    }

    fn close_host(&mut self, fd: usize) -> io::Result<()> {
        if let Some(flags) = self.flags[fd] {
            unsafe {
                if libc::fcntl(fd as i32, libc::F_SETFL, flags) < 0
                    || libc::dup2(self.null.as_raw_fd(), fd as i32) < 0
                {
                    return Err(io::Error::last_os_error());
                }
            }
            self.flags[fd] = None;
        }
        Ok(())
    }

    pub fn outputs_done(&self) -> bool {
        self.outputs.len() == 2 && self.outputs.iter().all(|output| output.done)
    }

    pub fn signal(&mut self, signal: i32) -> io::Result<()> {
        if !(1..=64).contains(&signal) || self.signals.len() >= 16 {
            return Err(invalid("invalid or overflowing stdio signal request"));
        }
        self.signals.push_back(signal as u8);
        Ok(())
    }

    pub fn pump(&mut self) -> io::Result<()> {
        let input_fd = self.input.as_ref().unwrap().as_raw_fd();
        let mut poll = [libc::pollfd {
            fd: -1,
            events: 0,
            revents: 0,
        }; 6];
        if !self.input_eof && self.pending_input.is_empty() {
            poll[0] = libc::pollfd {
                fd: 0,
                events: libc::POLLIN,
                revents: 0,
            };
        }
        poll[3] = libc::pollfd {
            fd: if self.input_eof && self.pending_input.is_empty() {
                -1
            } else {
                input_fd
            },
            events: libc::POLLIN
                | if self.input_sent < self.pending_input.len() {
                    libc::POLLOUT
                } else {
                    0
                },
            revents: 0,
        };
        for (index, output) in self.outputs.iter().enumerate() {
            poll[4 + index] = libc::pollfd {
                fd: output.socket.as_raw_fd(),
                events: (if output.done {
                    0
                } else if output.reply.is_some() {
                    libc::POLLOUT
                } else if output.header_used < 4 || output.received < output.bytes.len() {
                    libc::POLLIN
                } else {
                    0
                }) | if index == 0 && !self.signals.is_empty() {
                    libc::POLLOUT
                } else {
                    0
                },
                revents: 0,
            };
            if poll[4 + index].events == 0 {
                poll[4 + index].fd = -1;
            }
            if output.done {
                continue;
            }
            if output.reply.is_none()
                && output.received == output.bytes.len()
                && output.sent < output.bytes.len()
            {
                poll[1 + index] = libc::pollfd {
                    fd: (1 + index) as i32,
                    events: libc::POLLOUT,
                    revents: 0,
                };
            }
        }
        if unsafe { libc::poll(poll.as_mut_ptr(), poll.len() as libc::nfds_t, 10) } < 0 {
            let error = io::Error::last_os_error();
            return if retry(&error) { Ok(()) } else { Err(error) };
        }
        let disconnected = libc::POLLERR | libc::POLLHUP | libc::POLLNVAL;
        if poll[3].revents & disconnected != 0 {
            return Err(invalid("stdio input transport disconnected"));
        }
        for index in 0..2 {
            if poll[4 + index].revents & disconnected != 0 {
                if !self.outputs[index].done {
                    return Err(invalid(
                        "stdio output transport disconnected before acknowledgement",
                    ));
                }
                if index == 0 {
                    self.signals.clear();
                }
            }
        }
        if poll[0].revents & libc::POLLNVAL != 0 {
            return Err(invalid("host stdin unavailable"));
        }
        if poll[3].revents & libc::POLLIN != 0 {
            let mut byte = [0];
            match self.input.as_mut().unwrap().read(&mut byte) {
                Ok(1) if byte[0] == CLOSED => {
                    self.input_eof = true;
                    self.pending_input.clear();
                    self.input_sent = 0;
                    self.close_host(0)?;
                }
                Err(error) if retry(&error) => {}
                _ => return Err(invalid("invalid guest stdin close response")),
            }
        }
        if !self.input_eof && poll[0].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR) != 0
        {
            self.nonblocking(0)?;
            let mut bytes = [0; CHUNK];
            let count = unsafe { libc::read(0, bytes.as_mut_ptr().cast(), bytes.len()) };
            if count >= 0 {
                self.pending_input
                    .extend_from_slice(&(count as u32).to_le_bytes());
                self.pending_input
                    .extend_from_slice(&bytes[..count as usize]);
                self.input_eof = count == 0;
            } else {
                let error = io::Error::last_os_error();
                if !retry(&error) {
                    return Err(error);
                }
            }
        }
        if self.input_sent < self.pending_input.len() && poll[3].revents & libc::POLLOUT != 0 {
            match self
                .input
                .as_mut()
                .unwrap()
                .write(&self.pending_input[self.input_sent..])
            {
                Ok(0) => return Err(invalid("stdio input disconnected")),
                Ok(count) => {
                    self.input_sent += count;
                    if self.input_sent == self.pending_input.len() {
                        self.pending_input.clear();
                        self.input_sent = 0;
                    }
                }
                Err(error) if retry(&error) => {}
                Err(error) => return Err(error),
            }
        }
        for index in 0..2 {
            let fd = index + 1;
            if self.outputs[index].done {
                continue;
            }
            if poll[4 + index].revents & libc::POLLIN != 0 {
                let output = &mut self.outputs[index];
                let result = if output.header_used < 4 {
                    output
                        .socket
                        .read(&mut output.header[output.header_used..])
                        .map(|count| {
                            output.header_used += count;
                            if output.header_used == 4 {
                                let length = u32::from_le_bytes(output.header) as usize;
                                if length > CHUNK {
                                    return Err(invalid("oversized guest stdio frame"));
                                }
                                output.bytes.resize(length, 0);
                                if length == 0 {
                                    output.reply = Some(ACK);
                                }
                            }
                            Ok(count)
                        })
                        .and_then(|result| result)
                } else {
                    output
                        .socket
                        .read(&mut output.bytes[output.received..])
                        .inspect(|count| output.received += count)
                };
                match result {
                    Ok(0) => return Err(invalid("guest stdio disconnected before EOF")),
                    Ok(_) => {}
                    Err(error) if retry(&error) => {}
                    Err(error) => return Err(error),
                }
            }
            if poll[fd].revents & (libc::POLLOUT | libc::POLLERR | libc::POLLHUP) != 0 {
                self.nonblocking(fd)?;
                let output = &mut self.outputs[index];
                let bytes = &output.bytes[output.sent..];
                let count = unsafe { libc::write(fd as i32, bytes.as_ptr().cast(), bytes.len()) };
                if count > 0 {
                    output.sent += count as usize;
                    if output.sent == output.bytes.len() {
                        output.bytes.clear();
                        output.received = 0;
                        output.sent = 0;
                        output.header_used = 0;
                    }
                } else {
                    let error = io::Error::last_os_error();
                    if error.kind() == io::ErrorKind::BrokenPipe {
                        output.reply = Some(CLOSED);
                    } else if !retry(&error) {
                        return Err(error);
                    }
                }
            }
            if let Some(reply) = self.outputs[index].reply {
                self.close_host(fd)?;
                match self.outputs[index].socket.write(&[reply]) {
                    Ok(1) => self.outputs[index].done = true,
                    Err(error) if retry(&error) => {}
                    _ => return Err(invalid("guest stdio acknowledgement failed")),
                }
            }
        }
        if let Some(signal) = self.signals.front().copied()
            && poll[4].revents & libc::POLLOUT != 0
        {
            match self.outputs[0].socket.write(&[signal]) {
                Ok(1) => {
                    self.signals.pop_front();
                }
                Err(error) if retry(&error) => {}
                Err(_) if self.outputs_done() => {
                    self.signals.clear();
                }
                _ => return Err(invalid("stdio signal delivery failed")),
            }
        }
        Ok(())
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        for (fd, flags) in self.flags.iter().enumerate() {
            if let Some(flags) = flags {
                unsafe {
                    libc::fcntl(fd as i32, libc::F_SETFL, *flags);
                }
            }
        }
        for path in &self.paths {
            let _ = std::fs::remove_file(path);
        }
    }
}
