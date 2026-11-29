//! Linux inherited byte streams relayed to the private workload pipes.
use crate::reaper;
use crate::syscall::{check, event, fd, retry};
use std::io;
use std::os::fd::AsRawFd;

/// Relay host bootstrap streams while the payload owns real guest pipes.
/// This preserves terminal=false even when manager was launched from a tty.
pub fn raw_wait(child: i32, streams: [i32; 3], pipes: &mut [[i32; 2]; 3]) -> io::Result<i32> {
    let pidfd = fd(
        check(
            unsafe { libc::syscall(libc::SYS_pidfd_open, child, 0) },
            "child pidfd",
        )? as _,
        "pidfd",
    )?;
    let mut buffers = [Vec::new(), Vec::new(), Vec::new()];
    let mut sent = [0usize; 3];
    let mut closed = [false; 3];
    let mut status = None;
    for fd in [
        streams[0],
        streams[1],
        streams[2],
        pipes[0][1],
        pipes[1][0],
        pipes[2][0],
    ] {
        let flags = check(
            unsafe { libc::fcntl(fd, libc::F_GETFL) } as _,
            "stream flags",
        )?;
        check(
            unsafe { libc::fcntl(fd, libc::F_SETFL, flags as i32 | libc::O_NONBLOCK) } as _,
            "stream nonblock",
        )?;
    }
    while status.is_none()
        || (1..3).any(|index| !closed[index] || sent[index] < buffers[index].len())
    {
        let sources = [streams[0], pipes[1][0], pipes[2][0]];
        let targets = [pipes[0][1], streams[1], streams[2]];
        let mut fds = Vec::new();
        for index in 0..3 {
            fds.push(event(
                if closed[index] || sent[index] < buffers[index].len() {
                    -1
                } else {
                    sources[index]
                },
                libc::POLLIN,
            ));
            fds.push(event(
                if sent[index] == buffers[index].len() {
                    -1
                } else {
                    targets[index]
                },
                libc::POLLOUT,
            ));
        }
        fds.push(event(
            if status.is_none() {
                pidfd.as_raw_fd()
            } else {
                -1
            },
            libc::POLLIN,
        ));
        crate::syscall::wait(&mut fds)?;
        for index in 0..3 {
            if fds[2 * index].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR) != 0 {
                let mut bytes = [0u8; 4096];
                let got =
                    unsafe { libc::read(sources[index], bytes.as_mut_ptr().cast(), bytes.len()) };
                if got > 0 {
                    buffers[index] = bytes[..got as usize].to_vec();
                    sent[index] = 0;
                } else if got == 0
                    || (index == 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EIO))
                {
                    closed[index] = true;
                    if index == 0 {
                        crate::syscall::close(&mut pipes[0][1]);
                    } else {
                        crate::syscall::close(&mut pipes[index][0]);
                    }
                } else if !retry() {
                    return Err(io::Error::last_os_error());
                }
            }
            if fds[2 * index + 1].revents & (libc::POLLOUT | libc::POLLERR | libc::POLLHUP) != 0 {
                let bytes = &buffers[index][sent[index]..];
                let wrote =
                    unsafe { libc::write(targets[index], bytes.as_ptr().cast(), bytes.len()) };
                if wrote > 0 {
                    sent[index] += wrote as usize;
                } else if wrote < 0
                    && io::Error::last_os_error().raw_os_error() == Some(libc::EPIPE)
                {
                    closed[index] = true;
                    buffers[index].clear();
                    sent[index] = 0;
                    if index == 0 {
                        crate::syscall::close(&mut pipes[0][1]);
                    } else {
                        crate::syscall::close(&mut pipes[index][0]);
                    }
                } else if !retry() {
                    return Err(io::Error::last_os_error());
                }
            }
        }
        if status.is_none() && fds[6].revents & libc::POLLIN != 0 {
            status = Some(reaper::reap(child)?);
            closed[0] = true;
            buffers[0].clear();
            sent[0] = 0;
            crate::syscall::close(&mut pipes[0][1]);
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
    fn bootstrap_streams_keep_pipe_semantics_and_drain_large_outputs() {
        let mut pipes = [[-1; 2]; 3];
        for pair in &mut pipes {
            assert_eq!(
                unsafe { libc::pipe2(pair.as_mut_ptr(), libc::O_CLOEXEC) },
                0
            );
        }
        let mut child = Command::new("sh")
            .args(["-c", "test ! -t 0 && cat; printf diagnostic >&2; exit 7"])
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
            local.push(left);
            remote.push(right);
        }
        let mut input = remote.remove(0);
        let payload = vec![b'x'; 9217];
        input.write_all(&payload).unwrap();
        input.shutdown(std::net::Shutdown::Write).unwrap();
        let readers: Vec<_> = remote
            .into_iter()
            .map(|mut stream| {
                std::thread::spawn(move || {
                    let mut bytes = Vec::new();
                    stream.read_to_end(&mut bytes).unwrap();
                    bytes
                })
            })
            .collect();
        let status = raw_wait(
            child.id() as _,
            [
                local[0].as_raw_fd(),
                local[1].as_raw_fd(),
                local[2].as_raw_fd(),
            ],
            &mut pipes,
        )
        .unwrap();
        assert_eq!(child.wait().unwrap_err().raw_os_error(), Some(libc::ECHILD));
        assert!(libc::WIFEXITED(status));
        assert_eq!(libc::WEXITSTATUS(status), 7);
        drop(local);
        let bytes: Vec<_> = readers
            .into_iter()
            .map(|thread| thread.join().unwrap())
            .collect();
        assert_eq!(bytes[0], payload);
        assert_eq!(bytes[1], b"diagnostic");
        for pair in &mut pipes {
            for fd in pair {
                close(fd);
            }
        }
    }
}
