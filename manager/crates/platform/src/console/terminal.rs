//! Interactive UART bytes plus a private virtio-port terminal control channel.
//! The supervisor owns host terminal I/O; QEMU has no host TTY descriptors.
use std::collections::VecDeque;
use std::io::{self, Write};
use std::mem::zeroed;
use std::os::fd::{AsFd, AsRawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::time::Duration;

use rustix::io::Errno;
use rustix::net::{RecvFlags, recv};
use tokio::sync::Notify;
use tokio::time::Instant;

use crate::console::transport::{
    accept, read_fd, read_retry, ready_fd, ready_raw, wait_ready, write_fd, write_retry,
};
use crate::fd::AsyncFdIo;
use crate::process::OwnedChild;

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

#[derive(Default)]
struct Buffer {
    bytes: Vec<u8>,
    sent: usize,
}

impl Buffer {
    fn empty(&self) -> bool {
        self.bytes.is_empty()
    }

    fn drain(&mut self, fd: i32) -> io::Result<usize> {
        if self.empty() {
            return Ok(0);
        }
        let left = &self.bytes[self.sent..];
        match write_fd(fd, left)? {
            Some(0) => Err(io::Error::new(
                io::ErrorKind::WriteZero,
                "terminal write made no progress",
            )),
            Some(count) => {
                self.sent += count;
                if self.sent == self.bytes.len() {
                    self.bytes.clear();
                    self.sent = 0;
                }
                Ok(count)
            }
            None => Ok(0),
        }
    }
}

pub struct Bridge {
    listeners: [UnixListener; 2],
    paths: [PathBuf; 2],
    sockets: Vec<UnixStream>,
    socket_ready: Vec<AsyncFdIo>,
    input: Buffer,
    output: Buffer,
    controls: VecDeque<[u8; FRAME]>,
    control_sent: usize,
    flags: [Option<i32>; 2],
    host_ready: [Option<AsyncFdIo>; 2],
    termios: Option<libc::termios>,
    hung_up: bool,
    output_closed: bool,
    notify: Notify,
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
            socket_ready: Vec::new(),
            input: Buffer::default(),
            output: Buffer::default(),
            controls: VecDeque::new(),
            control_sent: 0,
            flags: [None; 2],
            host_ready: [None, None],
            termios: None,
            hung_up: false,
            output_closed: false,
            notify: Notify::new(),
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

    pub fn serial_chardev(&self) -> String {
        format!(
            "socket,id=gflux-stdio,path={}",
            self.serial_path().display()
        )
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

    pub async fn connect(&mut self, child: &mut OwnedChild) -> io::Result<()> {
        let deadline = Instant::now() + Duration::from_secs(10);
        for index in 0..2 {
            let socket = {
                let listener = &self.listeners[index];
                let ready = ready_fd(listener.as_fd())?;
                accept(
                    listener,
                    &ready,
                    child,
                    deadline,
                    "terminal connection failed",
                )
                .await?
            };
            self.sockets.push(socket);
        }
        self.sockets[1].write_all(&[HELLO])?;
        let mut socket_ready = Vec::new();
        for socket in &self.sockets {
            socket.set_nonblocking(true)?;
            socket_ready.push(ready_fd(socket.as_fd())?);
        }
        self.socket_ready = socket_ready;
        if unsafe { libc::isatty(0) } == 1 {
            let mut saved = unsafe { zeroed() };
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
            if let Some(flags) = self.flags[fd] {
                if unsafe { libc::fcntl(fd as i32, libc::F_SETFL, flags | libc::O_NONBLOCK) } < 0 {
                    return Err(io::Error::last_os_error());
                }
                self.host_ready[fd] = Some(ready_raw(fd as i32)?);
            }
        }
        Ok(())
    }

    fn enqueue(&mut self, frame: [u8; FRAME]) -> io::Result<()> {
        enqueue_control(&mut self.controls, self.control_sent, frame)?;
        self.notify.notify_one();
        Ok(())
    }

    pub fn resize(&mut self) -> io::Result<()> {
        if self.hung_up || self.termios.is_none() {
            return Ok(());
        }
        let mut size: libc::winsize = unsafe { zeroed() };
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
        let mut byte = [0u8; 1];
        match recv(
            &self.sockets[0],
            &mut byte,
            RecvFlags::PEEK | RecvFlags::DONTWAIT,
        ) {
            Ok(_) => Ok(true),
            Err(Errno::AGAIN) => Ok(false),
            Err(Errno::INTR) => Ok(true),
            Err(error) => Err(error.into()),
        }
    }

    pub async fn pump(&mut self) -> io::Result<()> {
        loop {
            if self.step()? {
                return Ok(());
            }
            let mut futures = Vec::new();
            if !self.hung_up
                && self.input.empty()
                && let Some(ready) = &self.host_ready[0]
            {
                futures.push(wait_ready(ready, false));
            }
            if !self.output_closed
                && !self.output.empty()
                && let Some(ready) = &self.host_ready[1]
            {
                futures.push(wait_ready(ready, true));
            }
            if self.output.empty() {
                futures.push(wait_ready(&self.socket_ready[0], false));
            }
            if !self.input.empty() {
                futures.push(wait_ready(&self.socket_ready[0], true));
            }
            futures.push(wait_ready(&self.socket_ready[1], false));
            if !self.controls.is_empty() {
                futures.push(wait_ready(&self.socket_ready[1], true));
            }
            futures.push(Box::pin(async {
                self.notify.notified().await;
                Ok(())
            }));
            let (result, _, remaining) = futures_util::future::select_all(futures).await;
            drop(remaining);
            result?;
        }
    }

    /// Apply every currently-ready nonblocking transfer; true when progress was made.
    fn step(&mut self) -> io::Result<bool> {
        let mut any = false;
        loop {
            let mut worked = false;
            if !self.hung_up && self.input.empty() {
                let mut bytes = [0; CHUNK];
                match read_fd(0, &mut bytes) {
                    Ok(Some(0)) => {
                        self.hangup()?;
                        worked = true;
                    }
                    Ok(Some(got)) => {
                        self.input.bytes.extend_from_slice(&bytes[..got]);
                        worked = true;
                    }
                    Ok(None) => {}
                    Err(error) if error.raw_os_error() == Some(libc::EIO) => {
                        self.hangup()?;
                        worked = true;
                    }
                    Err(error) if error.raw_os_error() == Some(libc::EBADF) => {
                        return Err(io::Error::other("invalid terminal input"));
                    }
                    Err(error) => return Err(error),
                }
            }
            if !self.output_closed && !self.output.empty() {
                match self.output.drain(1) {
                    Ok(0) => {}
                    Ok(_) => worked = true,
                    Err(error)
                        if matches!(
                            error.raw_os_error(),
                            Some(libc::EIO | libc::EPIPE | libc::EBADF)
                        ) =>
                    {
                        self.output_closed = true;
                        self.output = Buffer::default();
                        self.hangup()?;
                        worked = true;
                    }
                    Err(error) => return Err(error),
                }
            }
            if self.output.empty() {
                let mut bytes = [0; CHUNK];
                match read_retry(&self.sockets[0], &mut bytes)? {
                    Some(0) => return Err(io::Error::other("terminal UART disconnected")),
                    Some(count) => {
                        if !self.output_closed {
                            self.output.bytes.extend_from_slice(&bytes[..count]);
                        }
                        worked = true;
                    }
                    None => {}
                }
            }
            if !self.input.empty() {
                let uart = self.sockets[0].as_raw_fd();
                if self.input.drain(uart)? > 0 {
                    worked = true;
                }
            }
            if let Some(frame) = self.controls.front().copied() {
                let start = self.control_sent;
                let result = {
                    let slice = &frame[start..];
                    write_retry(&self.sockets[1], slice)?
                };
                match result {
                    Some(0) => return Err(io::Error::other("terminal control write failed")),
                    Some(count) => {
                        self.control_sent += count;
                        if self.control_sent == FRAME {
                            self.controls.pop_front();
                            self.control_sent = 0;
                        }
                        worked = true;
                    }
                    None => {}
                }
            }
            let mut probe = [0u8];
            match read_retry(&self.sockets[1], &mut probe)? {
                Some(0) => return Err(io::Error::other("terminal transport disconnected")),
                Some(_) => return Err(io::Error::other("unexpected terminal control input")),
                None => {}
            }
            if !worked {
                return Ok(any);
            }
            any = true;
        }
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
