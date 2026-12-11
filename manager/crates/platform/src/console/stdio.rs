//! Bounded, binary-safe OCI streams over ordinary virtio-serial ports.
//! EOF acknowledgement is a delivery barrier, not a timer-based drain guess.
use std::collections::VecDeque;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::fd::{AsFd, AsRawFd};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::time::Duration;

use tokio::sync::Notify;
use tokio::time::Instant;

use crate::console::transport::{
    accept, read_fd, read_retry, ready_fd, ready_raw, wait_ready, write_fd, write_retry,
};
use crate::fd::AsyncFdIo;
use crate::process::ManagedProcess;

const CHUNK: usize = 4096;
const HELLO: u8 = 0xa6;
const ACK: u8 = 0xa5;
const CLOSED: u8 = 0xe1;

fn invalid(text: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, text)
}

struct Output {
    socket: UnixStream,
    ready: AsyncFdIo,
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
    input_ready: Option<AsyncFdIo>,
    pending_input: Vec<u8>,
    input_sent: usize,
    input_eof: bool,
    outputs: Vec<Output>,
    flags: [Option<i32>; 3],
    host_ready: [Option<AsyncFdIo>; 3],
    null: File,
    signals: VecDeque<u8>,
    notify: Notify,
}

impl Bridge {
    pub fn new(directory: &Path) -> io::Result<Self> {
        let mut bridge = Self {
            listeners: Vec::new(),
            paths: Vec::new(),
            input: None,
            input_ready: None,
            pending_input: Vec::new(),
            input_sent: 0,
            input_eof: false,
            outputs: Vec::new(),
            flags: [None; 3],
            host_ready: [None, None, None],
            null: OpenOptions::new()
                .read(true)
                .write(true)
                .open("/dev/null")?,
            signals: VecDeque::new(),
            notify: Notify::new(),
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
            args.extend([
                "-chardev".into(),
                format!(
                    "socket,id=stdio-{index},path={}",
                    self.paths[index].display()
                ),
                "-device".into(),
                format!(
                    "virtserialport,bus=gflux-stdio.0,nr={},chardev=stdio-{index},name=gflux.{name}",
                    index + 1
                ),
            ]);
        }
        args
    }

    pub async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()> {
        let deadline = Instant::now() + Duration::from_secs(10);
        for fd in 0..3 {
            self.nonblocking(fd)?;
        }
        for index in 0..3 {
            let mut socket = {
                let listener = &self.listeners[index];
                let ready = ready_fd(listener.as_fd())?;
                accept(
                    listener,
                    &ready,
                    child,
                    deadline,
                    "virtio stdio connection failed",
                )
                .await?
            };
            socket.write_all(&[HELLO])?;
            socket.set_nonblocking(true)?;
            let ready = ready_fd(socket.as_fd())?;
            if index == 0 {
                self.input = Some(socket);
                self.input_ready = Some(ready);
            } else {
                self.outputs.push(Output {
                    socket,
                    ready,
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
        for fd in 0..3 {
            if self.flags[fd].is_some() {
                self.host_ready[fd] = Some(ready_raw(fd as i32)?);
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
            self.host_ready[fd] = None;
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
        self.notify.notify_one();
        Ok(())
    }

    pub async fn pump(&mut self) -> io::Result<()> {
        loop {
            if self.step()? {
                return Ok(());
            }
            let mut futures = Vec::new();
            if !self.input_eof && self.pending_input.is_empty() {
                if let Some(ready) = &self.host_ready[0] {
                    futures.push(wait_ready(ready, false));
                }
            }
            if self.input.is_some() && !(self.input_eof && self.pending_input.is_empty()) {
                if let Some(ready) = &self.input_ready {
                    futures.push(wait_ready(ready, false));
                    if self.input_sent < self.pending_input.len() {
                        futures.push(wait_ready(ready, true));
                    }
                }
            }
            for (index, output) in self.outputs.iter().enumerate() {
                if !output.done {
                    if output.reply.is_none()
                        && (output.header_used < 4 || output.received < output.bytes.len())
                    {
                        futures.push(wait_ready(&output.ready, false));
                    }
                    if output.reply.is_none()
                        && output.received == output.bytes.len()
                        && output.sent < output.bytes.len()
                    {
                        if let Some(ready) = &self.host_ready[index + 1] {
                            futures.push(wait_ready(ready, true));
                        }
                    }
                }
                if output.reply.is_some() || (index == 0 && !self.signals.is_empty()) {
                    futures.push(wait_ready(&output.ready, true));
                }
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
            let input_active =
                self.input.is_some() && !(self.input_eof && self.pending_input.is_empty());
            if input_active {
                let mut byte = [0u8];
                let result = read_retry(self.input.as_ref().unwrap(), &mut byte)?;
                match result {
                    Some(1) if byte[0] == CLOSED => {
                        self.input_eof = true;
                        self.pending_input.clear();
                        self.input_sent = 0;
                        self.close_host(0)?;
                        worked = true;
                    }
                    Some(1) => return Err(invalid("invalid guest stdin close response")),
                    Some(0) => return Err(invalid("stdio input transport disconnected")),
                    Some(_) => return Err(invalid("invalid guest stdin close response")),
                    None => {}
                }
            }
            if !self.input_eof && self.pending_input.is_empty() {
                let mut bytes = [0; CHUNK];
                match read_fd(0, &mut bytes) {
                    Ok(Some(count)) => {
                        self.pending_input
                            .extend_from_slice(&(count as u32).to_le_bytes());
                        self.pending_input.extend_from_slice(&bytes[..count]);
                        self.input_eof = count == 0;
                        worked = true;
                    }
                    Ok(None) => {}
                    Err(error) if error.raw_os_error() == Some(libc::EBADF) => {
                        return Err(invalid("host stdin unavailable"));
                    }
                    Err(error) => return Err(error),
                }
            }
            if self.input_sent < self.pending_input.len() {
                let result = {
                    let input = self.input.as_ref().unwrap();
                    write_retry(input, &self.pending_input[self.input_sent..])?
                };
                match result {
                    Some(0) => return Err(invalid("stdio input disconnected")),
                    Some(count) => {
                        self.input_sent += count;
                        if self.input_sent == self.pending_input.len() {
                            self.pending_input.clear();
                            self.input_sent = 0;
                        }
                        worked = true;
                    }
                    None => {}
                }
            }
            for index in 0..self.outputs.len() {
                if self.outputs[index].done {
                    continue;
                }
                let fd = index + 1;
                {
                    let output = &mut self.outputs[index];
                    if output.reply.is_none()
                        && (output.header_used < 4 || output.received < output.bytes.len())
                    {
                        if output.header_used < 4 {
                            let result = {
                                let slice = &mut output.header[output.header_used..];
                                read_retry(&output.socket, slice)?
                            };
                            match result {
                                Some(0) => {
                                    return Err(invalid("guest stdio disconnected before EOF"));
                                }
                                Some(count) => {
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
                                    worked = true;
                                }
                                None => {}
                            }
                        } else {
                            let start = output.received;
                            let result = {
                                let slice = &mut output.bytes[start..];
                                read_retry(&output.socket, slice)?
                            };
                            match result {
                                Some(0) => {
                                    return Err(invalid("guest stdio disconnected before EOF"));
                                }
                                Some(count) => {
                                    output.received += count;
                                    worked = true;
                                }
                                None => {}
                            }
                        }
                    }
                    if output.reply.is_none()
                        && output.received == output.bytes.len()
                        && output.sent < output.bytes.len()
                    {
                        let start = output.sent;
                        let result = {
                            let slice = &output.bytes[start..];
                            write_fd(fd as i32, slice)
                        };
                        match result {
                            Ok(Some(0)) => {
                                return Err(io::Error::from(io::ErrorKind::WriteZero));
                            }
                            Ok(Some(count)) => {
                                output.sent += count;
                                if output.sent == output.bytes.len() {
                                    output.bytes.clear();
                                    output.received = 0;
                                    output.sent = 0;
                                    output.header_used = 0;
                                }
                                worked = true;
                            }
                            Ok(None) => {}
                            Err(error) if error.kind() == io::ErrorKind::BrokenPipe => {
                                output.reply = Some(CLOSED);
                                worked = true;
                            }
                            Err(error) => return Err(error),
                        }
                    }
                }
                if self.outputs[index].reply.is_some() {
                    let had_host = self.flags[fd].is_some();
                    self.close_host(fd)?;
                    if had_host {
                        worked = true;
                    }
                    let reply = self.outputs[index].reply.unwrap();
                    let result = write_retry(&self.outputs[index].socket, &[reply])?;
                    match result {
                        Some(1) => {
                            self.outputs[index].done = true;
                            worked = true;
                        }
                        Some(_) => {
                            return Err(invalid("guest stdio acknowledgement failed"));
                        }
                        None => {}
                    }
                }
            }
            if let Some(signal) = self.signals.front().copied() {
                let result = if let Some(output) = self.outputs.first() {
                    write_retry(&output.socket, &[signal])
                } else {
                    Ok(None)
                };
                match result {
                    Ok(Some(1)) => {
                        self.signals.pop_front();
                        worked = true;
                    }
                    Ok(Some(_)) => return Err(invalid("stdio signal delivery failed")),
                    Ok(None) => {}
                    Err(_)
                        if self.outputs_done()
                            || self.outputs.first().is_some_and(|output| output.done) =>
                    {
                        self.signals.clear();
                        worked = true;
                    }
                    Err(_) => return Err(invalid("stdio signal delivery failed")),
                }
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
        for (fd, flags) in self.flags.iter().enumerate() {
            if let Some(flags) = flags {
                unsafe {
                    libc::fcntl(fd as i32, libc::F_SETFL, *flags);
                }
            }
        }
        for path in &self.paths {
            let _ = fs::remove_file(path);
        }
    }
}
