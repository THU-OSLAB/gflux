//! Guest uos ports: framed stdio, terminal control frames and terminal device.
use crate::mount;
use crate::reaper;
use crate::syscall::{check, event, fd, retry, string};
use std::io;
use std::os::fd::{AsRawFd, OwnedFd};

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
                check(
                    unsafe {
                        libc::mknod(
                            node.as_ptr(),
                            libc::S_IFCHR | 0o600,
                            libc::makedev(major, minor),
                        )
                    } as _,
                    "port device",
                )?;
                ports[index] = Some(fd(
                    unsafe {
                        libc::open(
                            node.as_ptr(),
                            libc::O_RDWR | libc::O_NONBLOCK | libc::O_CLOEXEC | libc::O_NOFOLLOW,
                        )
                    },
                    "port open",
                )?);
            }
        }
        for index in 0..names.len() {
            if ready[index] {
                continue;
            }
            if let Some(fd) = &ports[index] {
                let mut byte = [0u8];
                let got = unsafe { libc::read(fd.as_raw_fd(), byte.as_mut_ptr().cast(), 1) };
                if got == 1 {
                    if byte[0] != hello {
                        return Err(io::Error::other("port protocol hello"));
                    }
                    ready[index] = true;
                } else if got < 0 && !retry() {
                    return Err(io::Error::last_os_error());
                }
            }
        }
        if ready.iter().all(|value| *value) {
            check(
                unsafe { libc::umount(c"/gflux-sys".as_ptr()) } as _,
                "port sysfs unmount",
            )?;
            std::fs::remove_dir("/gflux-sys")?;
            return Ok(ports.into_iter().map(Option::unwrap).collect());
        }
        unsafe {
            libc::usleep(1000);
        }
    }
    Err(io::Error::other("virtio ports ready timeout"))
}

pub fn terminal_device() -> io::Result<OwnedFd> {
    let mut device = 0u32;
    check(
        unsafe { libc::ioctl(0, 0x80045432u64, &mut device) } as _,
        "terminal identity",
    )?;
    check(
        unsafe {
            libc::mknod(
                c"/gflux-terminal".as_ptr(),
                libc::S_IFCHR | 0o600,
                device as _,
            )
        } as _,
        "terminal node",
    )?;
    let fd = fd(
        unsafe {
            libc::open(
                c"/gflux-terminal".as_ptr(),
                libc::O_RDWR | libc::O_NOCTTY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            )
        },
        "terminal open",
    )?;
    std::fs::remove_file("/gflux-terminal")?;
    Ok(fd)
}

pub fn terminal_wait(child: i32, port: &OwnedFd, terminal: &OwnedFd) -> io::Result<i32> {
    let pidfd = fd(
        check(
            unsafe { libc::syscall(libc::SYS_pidfd_open, child, 0) },
            "child pidfd",
        )? as _,
        "pidfd",
    )?;
    let mut frame = [0u8; 12];
    let mut have = 0;
    let mut hung_up = false;
    loop {
        let mut fds = [
            event(port.as_raw_fd(), libc::POLLIN),
            event(pidfd.as_raw_fd(), libc::POLLIN),
        ];
        crate::syscall::wait(&mut fds)?;
        if fds[1].revents & libc::POLLIN != 0 {
            return reaper::reap(child);
        }
        if fds[0].revents & libc::POLLIN != 0 {
            let got = unsafe {
                libc::read(
                    port.as_raw_fd(),
                    frame[have..].as_mut_ptr().cast(),
                    12 - have,
                )
            };
            if got > 0 {
                have += got as usize;
            } else if got == 0 || !retry() {
                return Err(io::Error::other("terminal control read"));
            }
            if have == 12 {
                match frame[0] {
                    1 => {
                        let word = |at| u16::from_le_bytes([frame[at], frame[at + 1]]);
                        let size = libc::winsize {
                            ws_row: word(4),
                            ws_col: word(6),
                            ws_xpixel: word(8),
                            ws_ypixel: word(10),
                        };
                        if size.ws_row == 0 || size.ws_col == 0 {
                            return Err(io::Error::other("terminal dimensions"));
                        }
                        if !hung_up {
                            check(
                                unsafe {
                                    libc::ioctl(terminal.as_raw_fd(), libc::TIOCSWINSZ, &size)
                                } as _,
                                "terminal resize",
                            )?;
                        }
                    }
                    2 => {
                        if !hung_up {
                            check(
                                unsafe { libc::ioctl(terminal.as_raw_fd(), 0x5437u64) } as _,
                                "terminal hangup",
                            )?;
                        }
                        hung_up = true;
                    }
                    3 if frame[5..] == [0; 7] => reaper::signal(child, frame[4])?,
                    _ => return Err(io::Error::other("terminal control frame")),
                }
                have = 0;
            }
        }
        crate::syscall::disconnected(fds[0].revents)?;
    }
}

#[derive(Default)]
struct Output {
    bytes: Vec<u8>,
    sent: usize,
    eof: bool,
    acknowledged: bool,
}

pub fn stream_wait(child: i32, ports: &[OwnedFd], pipes: &mut [[i32; 2]; 3]) -> io::Result<i32> {
    let pidfd = fd(
        check(
            unsafe { libc::syscall(libc::SYS_pidfd_open, child, 0) },
            "child pidfd",
        )? as _,
        "pidfd",
    )?;
    for index in 0..3 {
        let fd = if index == 0 {
            pipes[0][1]
        } else {
            pipes[index][0]
        };
        check(
            unsafe { libc::fcntl(fd, libc::F_SETFL, libc::O_NONBLOCK) } as _,
            "stdio nonblock",
        )?;
    }
    let mut output = [Output::default(), Output::default()];
    let mut header = [0u8; 4];
    let (mut header_have, mut size, mut have, mut sent) = (0, 0, 0, 0);
    let mut input = [0u8; 4096];
    let mut input_closed = false;
    let mut notify_closed = false;
    let mut status = None;
    while status.is_none() || output.iter().any(|out| !out.acknowledged) || notify_closed {
        let mut fds = vec![
            event(
                ports[0].as_raw_fd(),
                if !input_closed && (size == 0 || have < size) {
                    libc::POLLIN
                } else {
                    0
                } | if notify_closed { libc::POLLOUT } else { 0 },
            ),
            event(
                if input_closed { -1 } else { pipes[0][1] },
                if size > 0 && have == size {
                    libc::POLLOUT
                } else {
                    0
                },
            ),
        ];
        for (index, out) in output.iter().enumerate() {
            fds.push(event(
                if out.eof || out.sent != out.bytes.len() {
                    -1
                } else {
                    pipes[index + 1][0]
                },
                libc::POLLIN,
            ));
        }
        for (index, out) in output.iter().enumerate() {
            fds.push(event(
                if out.acknowledged && status.is_some() {
                    -1
                } else {
                    ports[index + 1].as_raw_fd()
                },
                libc::POLLIN
                    | if !out.acknowledged && out.sent < out.bytes.len() {
                        libc::POLLOUT
                    } else {
                        0
                    },
            ));
        }
        fds.push(event(
            if status.is_some() {
                -1
            } else {
                pidfd.as_raw_fd()
            },
            libc::POLLIN,
        ));
        crate::syscall::wait(&mut fds)?;
        if fds[0].revents & libc::POLLIN != 0 {
            let buffer = if header_have < 4 {
                &mut header[header_have..]
            } else {
                &mut input[have..size]
            };
            let got = unsafe {
                libc::read(
                    ports[0].as_raw_fd(),
                    buffer.as_mut_ptr().cast(),
                    buffer.len(),
                )
            };
            if got > 0 {
                if header_have < 4 {
                    header_have += got as usize;
                    if header_have == 4 {
                        size = u32::from_le_bytes(header) as usize;
                        if size > 4096 {
                            return Err(io::Error::other("stdio frame length"));
                        }
                        if size == 0 {
                            input_closed = true;
                            crate::syscall::close(&mut pipes[0][1]);
                        }
                    }
                } else {
                    have += got as usize;
                }
            } else if got == 0 || !retry() {
                return Err(io::Error::other("stdio input frame"));
            }
        }
        if fds[1].revents & libc::POLLOUT != 0 {
            let wrote =
                unsafe { libc::write(pipes[0][1], input[sent..size].as_ptr().cast(), size - sent) };
            if wrote > 0 {
                sent += wrote as usize;
                if sent == size {
                    header_have = 0;
                    size = 0;
                    have = 0;
                    sent = 0;
                }
            } else if !retry() && io::Error::last_os_error().raw_os_error() != Some(libc::EPIPE) {
                return Err(io::Error::last_os_error());
            }
        }
        if !input_closed && fds[1].revents & (libc::POLLHUP | libc::POLLERR) != 0 {
            crate::syscall::close(&mut pipes[0][1]);
            input_closed = true;
            notify_closed = true;
        }
        if notify_closed && fds[0].revents & libc::POLLOUT != 0 {
            let wrote = unsafe { libc::write(ports[0].as_raw_fd(), [0xe1u8].as_ptr().cast(), 1) };
            if wrote == 1 {
                notify_closed = false;
            } else if !retry() {
                return Err(io::Error::last_os_error());
            }
        }
        crate::syscall::disconnected(fds[0].revents)?;
        for (index, out) in output.iter_mut().enumerate() {
            let port = ports[index + 1].as_raw_fd();
            if fds[4 + index].revents & libc::POLLIN != 0 {
                let mut reply = 0u8;
                let got = unsafe { libc::read(port, (&mut reply as *mut u8).cast(), 1) };
                if got == 1 {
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
                        crate::syscall::close(&mut pipes[index + 1][0]);
                        out.eof = true;
                        out.acknowledged = true;
                    }
                } else if got == 0 || !retry() {
                    return Err(io::Error::other("stdio output reply"));
                }
            }
            if out.acknowledged {
                continue;
            }
            if fds[2 + index].revents & (libc::POLLIN | libc::POLLHUP) != 0 {
                let mut bytes = [0u8; 4096];
                let got = unsafe {
                    libc::read(pipes[index + 1][0], bytes.as_mut_ptr().cast(), bytes.len())
                };
                if got >= 0 {
                    out.bytes = (got as u32).to_le_bytes().to_vec();
                    out.bytes.extend_from_slice(&bytes[..got as usize]);
                    out.sent = 0;
                    if got == 0 {
                        out.eof = true;
                        crate::syscall::close(&mut pipes[index + 1][0]);
                    }
                } else if !retry() {
                    return Err(io::Error::last_os_error());
                }
            }
            if fds[4 + index].revents & libc::POLLOUT != 0 {
                let wrote = unsafe {
                    libc::write(
                        port,
                        out.bytes[out.sent..].as_ptr().cast(),
                        out.bytes.len() - out.sent,
                    )
                };
                if wrote > 0 {
                    out.sent += wrote as usize;
                } else if !retry() {
                    return Err(io::Error::last_os_error());
                }
            }
            crate::syscall::disconnected(fds[4 + index].revents)?;
        }
        if status.is_none() && fds[6].revents & libc::POLLIN != 0 {
            status = Some(reaper::reap(child)?);
            if !input_closed {
                crate::syscall::close(&mut pipes[0][1]);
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
    use crate::syscall::close;
    use std::io::{Read, Write};
    use std::os::fd::{FromRawFd, IntoRawFd, OwnedFd};
    use std::os::unix::net::UnixStream;
    use std::process::{Command, Stdio};

    #[test]
    fn framed_streams_drain_before_acknowledged_exit() {
        let mut pipes = [[-1; 2]; 3];
        for pair in &mut pipes {
            assert_eq!(
                unsafe { libc::pipe2(pair.as_mut_ptr(), libc::O_CLOEXEC) },
                0
            );
        }
        let mut child = Command::new("sh")
            .args(["-c", "cat; printf diagnostic >&2; exit 7"])
            .stdin(unsafe { Stdio::from_raw_fd(pipes[0][0]) })
            .stdout(unsafe { Stdio::from_raw_fd(pipes[1][1]) })
            .stderr(unsafe { Stdio::from_raw_fd(pipes[2][1]) })
            .spawn()
            .unwrap();
        pipes[0][0] = -1;
        pipes[1][1] = -1;
        pipes[2][1] = -1;
        let mut local = Vec::new();
        let mut remote = Vec::new();
        for _ in 0..3 {
            let (left, right) = UnixStream::pair().unwrap();
            left.set_nonblocking(true).unwrap();
            local.push(unsafe { OwnedFd::from_raw_fd(left.into_raw_fd()) });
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
        for pair in &mut pipes {
            for fd in pair {
                close(fd);
            }
        }
    }
}
