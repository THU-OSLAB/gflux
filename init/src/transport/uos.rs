//! Guest uos ports: framed stdio, terminal control frames and terminal device.
use crate::mount;
use crate::reaper;
use crate::syscall::{check, disconnected, string, wait};
use rustix::event::{PollFd, PollFlags};
use rustix::fs::{CWD, FileType, Mode, OFlags, makedev, mknodat, open};
use rustix::io::Errno;
use rustix::mount::UnmountFlags;
use rustix::termios::{Winsize, tcsetwinsize};
use std::io;
use std::os::fd::{AsFd, AsRawFd, OwnedFd};

use super::{child_pidfd, nonblocking};

pub fn ports(names: &[&str], hello: u8) -> io::Result<Vec<OwnedFd>> {
    mount::mkdir("/gflux-sys", 0o700)?;
    mount::mount(
        Some(c"sysfs"),
        c"/gflux-sys",
        Some(c"sysfs"),
        libc::MS_RDONLY | libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        None,
    )?;
    let mut ports: Vec<Option<OwnedFd>> = (0..names.len()).map(|_| None).collect();
    let mut ready = vec![false; names.len()];
    for _ in 0..10000 {
        if let Ok(directory) = std::fs::read_dir("/gflux-sys/class/virtio-ports") {
            for entry in directory {
                let entry = entry?;
                let Ok(name) = std::fs::read_to_string(entry.path().join("name")) else {
                    continue;
                };
                let Some(index) = names
                    .iter()
                    .position(|expected| *expected == name.trim_end())
                else {
                    continue;
                };
                if ports[index].is_some() {
                    continue;
                }
                let device = std::fs::read_to_string(entry.path().join("dev"))?;
                let (major, minor) = device
                    .trim()
                    .split_once(':')
                    .ok_or_else(|| io::Error::other("virtio device number"))?;
                let (major, minor) = (
                    major.parse().map_err(io::Error::other)?,
                    minor.parse().map_err(io::Error::other)?,
                );
                let node = string(&format!("/gflux-stream-{index}"))?;
                mknodat(
                    CWD,
                    &node,
                    FileType::CharacterDevice,
                    Mode::from_bits_retain(0o600),
                    makedev(major, minor),
                )
                .map_err(|error| io::Error::other(format!("port device: {error}")))?;
                let port = open(
                    &node,
                    OFlags::RDWR | OFlags::NONBLOCK | OFlags::CLOEXEC | OFlags::NOFOLLOW,
                    Mode::empty(),
                )
                .map_err(|error| io::Error::other(format!("port open: {error}")))?;
                ports[index] = Some(port);
            }
        }
        for index in 0..names.len() {
            if ready[index] {
                continue;
            }
            if let Some(fd) = &ports[index] {
                let mut byte = [0u8];
                match rustix::io::read(fd, &mut byte) {
                    Ok(1) => {
                        if byte[0] != hello {
                            return Err(io::Error::other("port protocol hello"));
                        }
                        ready[index] = true;
                    }
                    Ok(_) => {}
                    Err(Errno::INTR | Errno::AGAIN) => {}
                    Err(error) => return Err(error.into()),
                }
            }
        }
        if ready.iter().all(|value| *value) {
            rustix::mount::unmount(c"/gflux-sys", UnmountFlags::empty())
                .map_err(|error| io::Error::other(format!("port sysfs unmount: {error}")))?;
            std::fs::remove_dir("/gflux-sys")?;
            return Ok(ports.into_iter().map(Option::unwrap).collect());
        }
        std::thread::sleep(std::time::Duration::from_micros(1000));
    }
    Err(io::Error::other("virtio ports ready timeout"))
}

pub fn terminal_device() -> io::Result<OwnedFd> {
    let mut device = 0u32;
    // SAFETY: file descriptor 0 is the console and TIOCGDEV writes one u32.
    let result = unsafe { libc::ioctl(0, libc::TIOCGDEV, &mut device) };
    check(result as _, "terminal identity")?;
    mknodat(
        CWD,
        c"/gflux-terminal",
        FileType::CharacterDevice,
        Mode::from_bits_retain(0o600),
        device as u64,
    )
    .map_err(|error| io::Error::other(format!("terminal node: {error}")))?;
    let fd = open(
        c"/gflux-terminal",
        OFlags::RDWR | OFlags::NOCTTY | OFlags::CLOEXEC | OFlags::NOFOLLOW,
        Mode::empty(),
    )
    .map_err(|error| io::Error::other(format!("terminal open: {error}")))?;
    std::fs::remove_file("/gflux-terminal")?;
    Ok(fd)
}

pub fn terminal_wait(child: i32, port: &OwnedFd, terminal: &OwnedFd) -> io::Result<i32> {
    let pidfd = child_pidfd(child)?;
    let mut frame = [0u8; 12];
    let mut have = 0;
    let mut hung_up = false;
    loop {
        let mut fds = [
            PollFd::new(port, PollFlags::IN),
            PollFd::new(&pidfd, PollFlags::IN),
        ];
        wait(&mut fds)?;
        let port_events = fds[0].revents();
        let pid_events = fds[1].revents();
        if pid_events.contains(PollFlags::IN) {
            return reaper::reap(child);
        }
        if port_events.contains(PollFlags::IN) {
            match rustix::io::read(port, &mut frame[have..]) {
                Ok(0) => return Err(io::Error::other("terminal control read")),
                Ok(count) => have += count,
                Err(Errno::INTR | Errno::AGAIN) => {}
                Err(_) => return Err(io::Error::other("terminal control read")),
            }
            if have == 12 {
                match frame[0] {
                    1 => {
                        let word = |at| u16::from_le_bytes([frame[at], frame[at + 1]]);
                        let size = Winsize {
                            ws_row: word(4),
                            ws_col: word(6),
                            ws_xpixel: word(8),
                            ws_ypixel: word(10),
                        };
                        if size.ws_row == 0 || size.ws_col == 0 {
                            return Err(io::Error::other("terminal dimensions"));
                        }
                        if !hung_up {
                            tcsetwinsize(terminal, size).map_err(|error| {
                                io::Error::other(format!("terminal resize: {error}"))
                            })?;
                        }
                    }
                    2 => {
                        if !hung_up {
                            // SAFETY: terminal is the open terminal descriptor and
                            // TIOCVHANGUP takes no argument.
                            let result =
                                unsafe { libc::ioctl(terminal.as_raw_fd(), libc::TIOCVHANGUP) };
                            check(result as _, "terminal hangup")?;
                        }
                        hung_up = true;
                    }
                    3 if frame[5..] == [0; 7] => reaper::signal(child, frame[4])?,
                    _ => return Err(io::Error::other("terminal control frame")),
                }
                have = 0;
            }
        }
        disconnected(port_events)?;
    }
}

#[derive(Default)]
struct Output {
    bytes: Vec<u8>,
    sent: usize,
    eof: bool,
    acknowledged: bool,
}

pub fn stream_wait(
    child: i32,
    ports: &[OwnedFd],
    pipes: &mut [[Option<OwnedFd>; 2]; 3],
) -> io::Result<i32> {
    let pidfd = child_pidfd(child)?;
    for fd in [&pipes[0][1], &pipes[1][0], &pipes[2][0]] {
        let Some(fd) = fd.as_ref() else {
            return Err(io::Error::other("stdio nonblock: closed descriptor"));
        };
        nonblocking(fd.as_fd(), "stdio nonblock", "stdio nonblock")?;
    }
    let mut output = [Output::default(), Output::default()];
    let mut header = [0u8; 4];
    let (mut header_have, mut size, mut have, mut sent) = (0, 0, 0, 0);
    let mut input = [0u8; 4096];
    let mut input_closed = false;
    let mut notify_closed = false;
    let mut status = None;
    while status.is_none() || output.iter().any(|out| !out.acknowledged) || notify_closed {
        let mut descriptors = Vec::new();
        let mut slots = Vec::new();
        let port0_flags = (if !input_closed && (size == 0 || have < size) {
            PollFlags::IN
        } else {
            PollFlags::empty()
        }) | (if notify_closed {
            PollFlags::OUT
        } else {
            PollFlags::empty()
        });
        descriptors.push(PollFd::new(&ports[0], port0_flags));
        slots.push(0usize);
        if !input_closed && let Some(pipe) = pipes[0][1].as_ref() {
            let flags = if size > 0 && have == size {
                PollFlags::OUT
            } else {
                PollFlags::empty()
            };
            descriptors.push(PollFd::new(pipe, flags));
            slots.push(1);
        }
        for (index, out) in output.iter().enumerate() {
            if !out.eof
                && out.sent == out.bytes.len()
                && let Some(pipe) = pipes[index + 1][0].as_ref()
            {
                descriptors.push(PollFd::new(pipe, PollFlags::IN));
                slots.push(2 + index);
            }
        }
        for (index, out) in output.iter().enumerate() {
            if !(out.acknowledged && status.is_some()) {
                let flags = PollFlags::IN
                    | if !out.acknowledged && out.sent < out.bytes.len() {
                        PollFlags::OUT
                    } else {
                        PollFlags::empty()
                    };
                descriptors.push(PollFd::new(&ports[index + 1], flags));
                slots.push(4 + index);
            }
        }
        if status.is_none() {
            descriptors.push(PollFd::new(&pidfd, PollFlags::IN));
            slots.push(6);
        }
        wait(&mut descriptors)?;
        let mut revents = [PollFlags::empty(); 7];
        for (descriptor, slot) in descriptors.iter().zip(slots) {
            revents[slot] = descriptor.revents();
        }
        drop(descriptors);
        if revents[0].contains(PollFlags::IN) {
            let buffer: &mut [u8] = if header_have < 4 {
                &mut header[header_have..]
            } else {
                &mut input[have..size]
            };
            match rustix::io::read(&ports[0], buffer) {
                Ok(0) => return Err(io::Error::other("stdio input frame")),
                Ok(count) => {
                    if header_have < 4 {
                        header_have += count;
                        if header_have == 4 {
                            size = u32::from_le_bytes(header) as usize;
                            if size > 4096 {
                                return Err(io::Error::other("stdio frame length"));
                            }
                            if size == 0 {
                                input_closed = true;
                                pipes[0][1] = None;
                            }
                        }
                    } else {
                        have += count;
                    }
                }
                Err(Errno::INTR | Errno::AGAIN) => {}
                Err(_) => return Err(io::Error::other("stdio input frame")),
            }
        }
        if revents[1].contains(PollFlags::OUT) {
            let result = match pipes[0][1].as_ref() {
                Some(pipe) => rustix::io::write(pipe, &input[sent..size]),
                None => Err(Errno::BADF),
            };
            match result {
                Ok(0) => {}
                Ok(count) => {
                    sent += count;
                    if sent == size {
                        header_have = 0;
                        size = 0;
                        have = 0;
                        sent = 0;
                    }
                }
                Err(Errno::INTR | Errno::AGAIN | Errno::PIPE) => {}
                Err(error) => return Err(error.into()),
            }
        }
        if !input_closed && revents[1].intersects(PollFlags::HUP | PollFlags::ERR) {
            pipes[0][1] = None;
            input_closed = true;
            notify_closed = true;
        }
        if notify_closed && revents[0].contains(PollFlags::OUT) {
            match rustix::io::write(&ports[0], &[0xe1u8]) {
                Ok(1) => notify_closed = false,
                Ok(_) => return Err(io::Error::other("stdio closed notification")),
                Err(Errno::INTR | Errno::AGAIN) => {}
                Err(error) => return Err(error.into()),
            }
        }
        disconnected(revents[0])?;
        for (index, out) in output.iter_mut().enumerate() {
            let port = &ports[index + 1];
            if revents[4 + index].contains(PollFlags::IN) {
                let mut reply = 0u8;
                match rustix::io::read(port, std::slice::from_mut(&mut reply)) {
                    Ok(1) => {
                        if (1..=64).contains(&reply) {
                            if status.is_none() {
                                reaper::signal(child, reply)?;
                            }
                        } else {
                            if reply != 0xe1
                                && !(reply == 0xa5 && out.eof && out.sent == out.bytes.len())
                            {
                                return Err(io::Error::other("stdio output acknowledgement"));
                            }
                            pipes[index + 1][0] = None;
                            out.eof = true;
                            out.acknowledged = true;
                        }
                    }
                    Err(Errno::INTR | Errno::AGAIN) => {}
                    Ok(_) | Err(_) => return Err(io::Error::other("stdio output reply")),
                }
            }
            if out.acknowledged {
                continue;
            }
            if revents[2 + index].intersects(PollFlags::IN | PollFlags::HUP) {
                let mut bytes = [0u8; 4096];
                let result = match pipes[index + 1][0].as_ref() {
                    Some(pipe) => rustix::io::read(pipe, &mut bytes),
                    None => Err(Errno::BADF),
                };
                match result {
                    Ok(count) => {
                        out.bytes = (count as u32).to_le_bytes().to_vec();
                        out.bytes.extend_from_slice(&bytes[..count]);
                        out.sent = 0;
                        if count == 0 {
                            out.eof = true;
                            pipes[index + 1][0] = None;
                        }
                    }
                    Err(Errno::INTR | Errno::AGAIN) => {}
                    Err(error) => return Err(error.into()),
                }
            }
            if revents[4 + index].contains(PollFlags::OUT) {
                let result = rustix::io::write(port, &out.bytes[out.sent..]);
                match result {
                    Ok(0) => {}
                    Ok(count) => out.sent += count,
                    Err(Errno::INTR | Errno::AGAIN) => {}
                    Err(error) => return Err(error.into()),
                }
            }
            disconnected(revents[4 + index])?;
        }
        if status.is_none() && revents[6].contains(PollFlags::IN) {
            status = Some(reaper::reap(child)?);
            if !input_closed {
                pipes[0][1] = None;
                input_closed = true;
                notify_closed = true;
            }
        }
    }
    Ok(status.unwrap())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::os::fd::OwnedFd;
    use std::os::unix::net::UnixStream;
    use std::process::{Command, Stdio};

    #[test]
    fn framed_streams_drain_before_acknowledged_exit() {
        let mut pipes: [[Option<OwnedFd>; 2]; 3] = [[None, None], [None, None], [None, None]];
        for pair in &mut pipes {
            let (read, write) = rustix::pipe::pipe_with(rustix::pipe::PipeFlags::CLOEXEC).unwrap();
            *pair = [Some(read), Some(write)];
        }
        let mut child = Command::new("sh")
            .args(["-c", "cat; printf diagnostic >&2; exit 7"])
            .stdin(Stdio::from(pipes[0][0].take().unwrap()))
            .stdout(Stdio::from(pipes[1][1].take().unwrap()))
            .stderr(Stdio::from(pipes[2][1].take().unwrap()))
            .spawn()
            .unwrap();
        let mut local = Vec::new();
        let mut remote = Vec::new();
        for _ in 0..3 {
            let (left, right) = UnixStream::pair().unwrap();
            left.set_nonblocking(true).unwrap();
            local.push(left.into());
            remote.push(right);
        }
        let mut input = remote.remove(0);
        input.write_all(&5u32.to_le_bytes()).unwrap();
        input.write_all(b"hello").unwrap();
        input.write_all(&0u32.to_le_bytes()).unwrap();
        let readers: Vec<_> = remote
            .into_iter()
            .map(|mut stream| {
                std::thread::spawn(move || {
                    let mut bytes = Vec::new();
                    loop {
                        let mut header = [0u8; 4];
                        stream.read_exact(&mut header).unwrap();
                        let count = u32::from_le_bytes(header) as usize;
                        if count == 0 {
                            stream.write_all(&[0xa5]).unwrap();
                            return bytes;
                        }
                        assert!(count <= 4096);
                        let start = bytes.len();
                        bytes.resize(start + count, 0);
                        stream.read_exact(&mut bytes[start..]).unwrap();
                    }
                })
            })
            .collect();
        let status = stream_wait(child.id() as _, &local, &mut pipes).unwrap();
        assert_eq!(child.wait().unwrap_err().raw_os_error(), Some(libc::ECHILD));
        assert!(libc::WIFEXITED(status));
        assert_eq!(libc::WEXITSTATUS(status), 7);
        let bytes: Vec<_> = readers
            .into_iter()
            .map(|thread| thread.join().unwrap())
            .collect();
        assert_eq!(bytes[0], b"hello");
        assert_eq!(bytes[1], b"diagnostic");
    }
}
