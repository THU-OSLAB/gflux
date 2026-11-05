//! Interactive UART bytes plus a private virtio-port terminal control channel.
//! The supervisor owns host terminal I/O; QEMU has no host TTY descriptors.
use std::collections::VecDeque;
use std::io::{self, Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

const CHUNK: usize = 4096;
const HELLO: u8 = 0xa7;
const RESIZE: u8 = 1;
const HANGUP: u8 = 2;
const SIGNAL: u8 = 3;
const FRAME: usize = 12;

fn enqueue_control(
    queue: &mut VecDeque<[u8; FRAME]>,
    sent: usize,
    frame: [u8; FRAME],
) -> io::Result<()> {
    // Resize is state: never replace a partially transmitted frame.
    if frame[0] == RESIZE
        && queue.back().is_some_and(|last| last[0] == RESIZE)
        && (queue.len() > 1 || sent == 0)
    {
        *queue.back_mut().unwrap() = frame;
        return Ok(());
    }
    if queue.len() >= 16 {
        return Err(io::Error::other("terminal control queue overflow"));
    }
    queue.push_back(frame);
    Ok(())
}

fn resize_frame(size: libc::winsize) -> [u8; FRAME] {
    let mut frame = [0; FRAME];
    frame[0] = RESIZE;
    for (index, value) in [size.ws_row, size.ws_col, size.ws_xpixel, size.ws_ypixel]
        .into_iter()
        .enumerate()
    {
        frame[4 + 2 * index..6 + 2 * index].copy_from_slice(&value.to_le_bytes());
    }
    frame
}

fn retry(error: &io::Error) -> bool {
    matches!(
        error.kind(),
        io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
    )
}

#[derive(Default)]
struct Buffer {
    bytes: Vec<u8>,
    sent: usize,
}

impl Buffer {
    fn empty(&self) -> bool {
        self.bytes.is_empty()
    }

    fn drain(&mut self, fd: i32) -> io::Result<()> {
        if self.empty() {
            return Ok(());
        }
        let left = &self.bytes[self.sent..];
        let count = unsafe { libc::write(fd, left.as_ptr().cast(), left.len()) };
        if count > 0 {
            self.sent += count as usize;
            if self.sent == self.bytes.len() {
                self.bytes.clear();
                self.sent = 0;
            }
        } else if count == 0 {
            return Err(io::Error::new(
                io::ErrorKind::WriteZero,
                "terminal write made no progress",
            ));
        } else {
            let error = io::Error::last_os_error();
            if !retry(&error) {
                return Err(error);
            }
        }
        Ok(())
    }
}

pub struct Bridge {
    listeners: [UnixListener; 2],
    paths: [PathBuf; 2],
    sockets: Vec<UnixStream>,
    input: Buffer,
    output: Buffer,
    controls: VecDeque<[u8; FRAME]>,
    control_sent: usize,
    flags: [Option<i32>; 2],
    termios: Option<libc::termios>,
    hung_up: bool,
    output_closed: bool,
}

impl Bridge {
    pub fn new(directory: &Path) -> io::Result<Self> {
        let paths = [
            directory.join("terminal-uart.sock"),
            directory.join("terminal-control.sock"),
        ];
        let listeners = [
            UnixListener::bind(&paths[0])?,
            UnixListener::bind(&paths[1])?,
        ];
        for listener in &listeners {
            listener.set_nonblocking(true)?;
        }
        let mut bridge = Self {
            listeners,
            paths,
            sockets: Vec::new(),
            input: Buffer::default(),
            output: Buffer::default(),
            controls: VecDeque::new(),
            control_sent: 0,
            flags: [None; 2],
            termios: None,
            hung_up: false,
            output_closed: false,
        };
        // Capture before changing shared open-file-description flags.
        for fd in 0..2 {
            let flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
            if flags < 0 {
                return Err(io::Error::last_os_error());
            }
            bridge.flags[fd as usize] = Some(flags);
        }
        Ok(bridge)
    }

    pub fn serial_path(&self) -> &Path {
        &self.paths[0]
    }

    pub fn qemu_args(&self) -> Vec<String> {
        vec![
            "-device".into(),
            "virtio-serial-pci,id=gflux-terminal,disable-legacy=on,max_ports=2,vectors=2".into(),
            "-chardev".into(),
            format!(
                "socket,id=terminal-control,path={}",
                self.paths[1].display()
            ),
            "-device".into(),
            "virtserialport,bus=gflux-terminal.0,nr=1,chardev=terminal-control,name=gflux.terminal"
                .into(),
        ]
    }

    pub fn connect(&mut self, child: &mut dyn crate::platform::ManagedProcess) -> io::Result<()> {
        let deadline = Instant::now() + Duration::from_secs(10);
        for listener in &self.listeners {
            loop {
                crate::platform::process::interrupted()?;
                match listener.accept() {
                    Ok((socket, _)) => {
                        self.sockets.push(socket);
                        break;
                    }
                    Err(error) if retry(&error) => {}
                    Err(error) => return Err(error),
                }
                if child.try_wait()?.is_some() || Instant::now() >= deadline {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "terminal connection failed",
                    ));
                }
                std::thread::sleep(Duration::from_millis(1));
            }
        }
        self.sockets[1].write_all(&[HELLO])?;
        for socket in &self.sockets {
            socket.set_nonblocking(true)?;
        }
        if unsafe { libc::isatty(0) } == 1 {
            let mut saved = unsafe { std::mem::zeroed() };
            if unsafe { libc::tcgetattr(0, &mut saved) } != 0 {
                return Err(io::Error::last_os_error());
            }
            self.termios = Some(saved);
            let mut raw = saved;
            unsafe {
                libc::cfmakeraw(&mut raw);
            }
            if unsafe { libc::tcsetattr(0, libc::TCSANOW, &raw) } != 0 {
                return Err(io::Error::last_os_error());
            }
        }
        for fd in 0..2 {
            if unsafe {
                libc::fcntl(
                    fd,
                    libc::F_SETFL,
                    self.flags[fd as usize].unwrap() | libc::O_NONBLOCK,
                )
            } < 0
            {
                return Err(io::Error::last_os_error());
            }
        }
        Ok(())
    }

    fn enqueue(&mut self, frame: [u8; FRAME]) -> io::Result<()> {
        enqueue_control(&mut self.controls, self.control_sent, frame)
    }

    pub fn resize(&mut self) -> io::Result<()> {
        if self.hung_up || self.termios.is_none() {
            return Ok(());
        }
        let mut size: libc::winsize = unsafe { std::mem::zeroed() };
        if unsafe { libc::ioctl(0, libc::TIOCGWINSZ, &mut size) } < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EIO) {
                return self.hangup();
            }
            return Err(io::Error::last_os_error());
        }
        // A zero dimension from a disappearing/unconfigured host PTY is not a resize.
        if size.ws_row == 0 || size.ws_col == 0 {
            return Ok(());
        }
        self.enqueue(resize_frame(size))
    }

    pub fn hangup(&mut self) -> io::Result<()> {
        if !self.hung_up {
            let mut frame = [0; FRAME];
            frame[0] = HANGUP;
            self.enqueue(frame)?;
            self.hung_up = true;
            self.input = Buffer::default();
        }
        Ok(())
    }

    pub fn signal(&mut self, signal: i32) -> io::Result<()> {
        if signal == libc::SIGHUP {
            return self.hangup();
        }
        if !(1..=64).contains(&signal) {
            return Err(io::Error::other("invalid terminal signal"));
        }
        let mut frame = [0; FRAME];
        frame[0] = SIGNAL;
        frame[4..8].copy_from_slice(&(signal as u32).to_le_bytes());
        self.enqueue(frame)
    }

    pub fn hung_up(&self) -> bool {
        self.hung_up
    }

    pub fn output_pending(&self) -> io::Result<bool> {
        if self.output_closed {
            return Ok(false);
        }
        if !self.output.empty() {
            return Ok(true);
        }
        let mut poll = libc::pollfd {
            fd: self.sockets[0].as_raw_fd(),
            events: libc::POLLIN,
            revents: 0,
        };
        if unsafe { libc::poll(&mut poll, 1, 0) } < 0 {
            let error = io::Error::last_os_error();
            return if retry(&error) { Ok(true) } else { Err(error) };
        }
        Ok(poll.revents & libc::POLLIN != 0)
    }

    pub fn pump(&mut self) -> io::Result<()> {
        let uart = self.sockets[0].as_raw_fd();
        let control = self.sockets[1].as_raw_fd();
        let mut polls = [
            libc::pollfd {
                fd: if !self.hung_up && self.input.empty() {
                    0
                } else {
                    -1
                },
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: if !self.output_closed && !self.output.empty() {
                    1
                } else {
                    -1
                },
                events: libc::POLLOUT,
                revents: 0,
            },
            libc::pollfd {
                fd: uart,
                events: (if self.output.empty() { libc::POLLIN } else { 0 })
                    | (if !self.input.empty() {
                        libc::POLLOUT
                    } else {
                        0
                    }),
                revents: 0,
            },
            libc::pollfd {
                fd: control,
                events: libc::POLLIN
                    | (if self.controls.is_empty() {
                        0
                    } else {
                        libc::POLLOUT
                    }),
                revents: 0,
            },
        ];
        if unsafe { libc::poll(polls.as_mut_ptr(), polls.len() as _, 10) } < 0 {
            let error = io::Error::last_os_error();
            return if retry(&error) { Ok(()) } else { Err(error) };
        }
        if polls[0].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR) != 0 {
            let mut bytes = [0; CHUNK];
            let got = unsafe { libc::read(0, bytes.as_mut_ptr().cast(), bytes.len()) };
            if got > 0 {
                self.input.bytes.extend_from_slice(&bytes[..got as usize]);
            } else if got == 0 || io::Error::last_os_error().raw_os_error() == Some(libc::EIO) {
                self.hangup()?;
            } else if !retry(&io::Error::last_os_error()) {
                return Err(io::Error::last_os_error());
            }
        }
        if polls[0].revents & libc::POLLNVAL != 0 {
            return Err(io::Error::other("invalid terminal input"));
        }
        if polls[1].revents & (libc::POLLHUP | libc::POLLERR | libc::POLLNVAL) != 0 {
            self.output_closed = true;
            self.output = Buffer::default();
            self.hangup()?;
        } else if polls[1].revents & libc::POLLOUT != 0
            && let Err(error) = self.output.drain(1)
        {
            if matches!(error.raw_os_error(), Some(libc::EIO | libc::EPIPE)) {
                self.output_closed = true;
                self.output = Buffer::default();
                self.hangup()?;
            } else {
                return Err(error);
            }
        }
        if polls[2].revents & libc::POLLIN != 0 {
            let mut bytes = [0; CHUNK];
            match self.sockets[0].read(&mut bytes) {
                Ok(0) => return Err(io::Error::other("terminal UART disconnected")),
                Ok(count) if !self.output_closed => {
                    self.output.bytes.extend_from_slice(&bytes[..count])
                }
                Ok(_) => {}
                Err(error) if retry(&error) => {}
                Err(error) => return Err(error),
            }
        }
        if polls[2].revents & libc::POLLOUT != 0 {
            self.input.drain(uart)?;
        }
        if polls[3].revents & libc::POLLOUT != 0
            && let Some(frame) = self.controls.front()
        {
            match self.sockets[1].write(&frame[self.control_sent..]) {
                Ok(0) => return Err(io::Error::other("terminal control write failed")),
                Ok(count) => {
                    self.control_sent += count;
                    if self.control_sent == FRAME {
                        self.controls.pop_front();
                        self.control_sent = 0;
                    }
                }
                Err(error) if retry(&error) => {}
                Err(error) => return Err(error),
            }
        }
        for poll in &polls[2..] {
            if poll.revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL) != 0 {
                return Err(io::Error::other("terminal transport disconnected"));
            }
        }
        if polls[3].revents & libc::POLLIN != 0 {
            return Err(io::Error::other("unexpected terminal control input"));
        }
        Ok(())
    }
}

impl Drop for Bridge {
    fn drop(&mut self) {
        if let Some(saved) = self.termios {
            unsafe {
                libc::tcsetattr(0, libc::TCSANOW, &saved);
            }
        }
        for (fd, flags) in self.flags.iter().enumerate() {
            if let Some(flags) = flags {
                unsafe {
                    libc::fcntl(fd as i32, libc::F_SETFL, *flags);
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn resize_wire_layout() {
        let frame = resize_frame(libc::winsize {
            ws_row: 41,
            ws_col: 117,
            ws_xpixel: 640,
            ws_ypixel: 480,
        });
        assert_eq!(frame, [RESIZE, 0, 0, 0, 41, 0, 117, 0, 0x80, 2, 0xe0, 1]);
    }

    #[test]
    fn resize_coalescing_preserves_partial_frames_and_event_order() {
        let mut queue = VecDeque::new();
        let mut frame = [0; FRAME];
        frame[0] = RESIZE;
        frame[4] = 30;
        enqueue_control(&mut queue, 0, frame).unwrap();
        frame[4] = 40;
        enqueue_control(&mut queue, 0, frame).unwrap();
        assert_eq!(queue.len(), 1);
        assert_eq!(queue[0][4], 40);
        frame[4] = 50;
        enqueue_control(&mut queue, 5, frame).unwrap();
        assert_eq!(queue.len(), 2);
        assert_eq!(queue[0][4], 40);
        frame[4] = 60;
        enqueue_control(&mut queue, 5, frame).unwrap();
        assert_eq!(queue.len(), 2);
        assert_eq!(queue[1][4], 60);
        frame[0] = HANGUP;
        enqueue_control(&mut queue, 5, frame).unwrap();
        frame[0] = RESIZE;
        enqueue_control(&mut queue, 5, frame).unwrap();
        assert_eq!(queue.len(), 4);
        assert_eq!(queue[2][0], HANGUP);
    }

    #[test]
    fn signal_queue_is_bounded() {
        let mut queue = VecDeque::new();
        let mut frame = [0; FRAME];
        frame[0] = SIGNAL;
        frame[4] = libc::SIGTERM as u8;
        for _ in 0..16 {
            enqueue_control(&mut queue, 0, frame).unwrap();
        }
        assert!(enqueue_control(&mut queue, 0, frame).is_err());
        assert_eq!(queue.len(), 16);
    }
}
