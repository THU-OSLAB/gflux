//! Linux inherited byte streams relayed to the private workload pipes.
use crate::reaper;
use crate::syscall::wait;
use rustix::event::{PollFd, PollFlags};
use rustix::io::Errno;
use std::io;
use std::os::fd::{AsFd, BorrowedFd, OwnedFd};

use rustix::fs::{OFlags, fcntl_getfl, fcntl_setfl};
use rustix::process::{Pid, PidfdFlags, pidfd_open};

#[derive(Clone, Copy)]
enum Action {
    Source(usize),
    Target(usize),
    Child,
}

/// Relay host bootstrap streams while the payload owns real guest pipes.
/// This preserves terminal=false even when manager was launched from a tty.
pub fn raw_wait(
    child: i32,
    streams: [BorrowedFd<'_>; 3],
    pipes: &mut [[Option<OwnedFd>; 2]; 3],
) -> io::Result<i32> {
    let pidfd = child_pidfd(child)?;
    let mut buffers = [Vec::new(), Vec::new(), Vec::new()];
    let mut sent = [0usize; 3];
    let mut closed = [false; 3];
    let mut status = None;
    for fd in streams {
        nonblocking(fd, "stream flags", "stream nonblock")?;
    }
    for fd in [&pipes[0][1], &pipes[1][0], &pipes[2][0]] {
        let Some(fd) = fd.as_ref() else {
            return Err(io::Error::other("stream flags: closed descriptor"));
        };
        nonblocking(fd.as_fd(), "stream flags", "stream nonblock")?;
    }
    while status.is_none()
        || (1..3).any(|index| !closed[index] || sent[index] < buffers[index].len())
    {
        let mut descriptors = Vec::new();
        let mut actions = Vec::new();
        for index in 0..3 {
            if !closed[index] && sent[index] >= buffers[index].len() {
                if index == 0 {
                    descriptors.push(PollFd::from_borrowed_fd(streams[0], PollFlags::IN));
                    actions.push(Action::Source(0));
                } else if let Some(fd) = pipes[index][0].as_ref() {
                    descriptors.push(PollFd::new(fd, PollFlags::IN));
                    actions.push(Action::Source(index));
                }
            }
            if sent[index] != buffers[index].len() {
                if index == 0 {
                    if let Some(fd) = pipes[0][1].as_ref() {
                        descriptors.push(PollFd::new(fd, PollFlags::OUT));
                        actions.push(Action::Target(0));
                    }
                } else {
                    descriptors.push(PollFd::from_borrowed_fd(streams[index], PollFlags::OUT));
                    actions.push(Action::Target(index));
                }
            }
        }
        if status.is_none() {
            descriptors.push(PollFd::new(&pidfd, PollFlags::IN));
            actions.push(Action::Child);
        }
        wait(&mut descriptors)?;
        let mut ready = Vec::new();
        for (descriptor, action) in descriptors.iter().zip(actions) {
            let events = descriptor.revents();
            if !events.is_empty() {
                ready.push((action, events));
            }
        }
        drop(descriptors);
        for (action, events) in ready {
            match action {
                Action::Source(index) => {
                    if events.intersects(PollFlags::IN | PollFlags::HUP | PollFlags::ERR) {
                        let mut bytes = [0u8; 4096];
                        let result = if index == 0 {
                            rustix::io::read(streams[0], &mut bytes)
                        } else if let Some(fd) = pipes[index][0].as_ref() {
                            rustix::io::read(fd, &mut bytes)
                        } else {
                            Err(Errno::BADF)
                        };
                        match result {
                            Ok(0) => {
                                closed[index] = true;
                                if index == 0 {
                                    pipes[0][1] = None;
                                } else {
                                    pipes[index][0] = None;
                                }
                            }
                            Ok(count) => {
                                buffers[index] = bytes[..count].to_vec();
                                sent[index] = 0;
                            }
                            Err(Errno::IO) if index == 0 => {
                                closed[0] = true;
                                pipes[0][1] = None;
                            }
                            Err(Errno::INTR | Errno::AGAIN) => {}
                            Err(error) => return Err(error.into()),
                        }
                    }
                }
                Action::Target(index) => {
                    if events.intersects(PollFlags::OUT | PollFlags::ERR | PollFlags::HUP) {
                        let result = if index == 0 {
                            match pipes[0][1].as_ref() {
                                Some(fd) => rustix::io::write(fd, &buffers[0][sent[0]..]),
                                None => Err(Errno::BADF),
                            }
                        } else {
                            rustix::io::write(streams[index], &buffers[index][sent[index]..])
                        };
                        match result {
                            Ok(0) => {}
                            Ok(count) => sent[index] += count,
                            Err(Errno::PIPE) => {
                                closed[index] = true;
                                buffers[index].clear();
                                sent[index] = 0;
                                if index == 0 {
                                    pipes[0][1] = None;
                                } else {
                                    pipes[index][0] = None;
                                }
                            }
                            Err(Errno::INTR | Errno::AGAIN) => {}
                            Err(error) => return Err(error.into()),
                        }
                    }
                }
                Action::Child => {
                    if events.contains(PollFlags::IN) {
                        status = Some(reaper::reap(child)?);
                        closed[0] = true;
                        buffers[0].clear();
                        sent[0] = 0;
                        pipes[0][1] = None;
                    }
                }
            }
        }
    }
    Ok(status.unwrap())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::os::fd::AsFd;
    use std::os::unix::net::UnixStream;
    use std::process::{Command, Stdio};

    #[test]
    fn bootstrap_streams_keep_pipe_semantics_and_drain_large_outputs() {
        let mut pipes: [[Option<OwnedFd>; 2]; 3] = [[None, None], [None, None], [None, None]];
        for pair in &mut pipes {
            let (read, write) = rustix::pipe::pipe_with(rustix::pipe::PipeFlags::CLOEXEC).unwrap();
            *pair = [Some(read), Some(write)];
        }
        let mut child = Command::new("sh")
            .args(["-c", "test ! -t 0 && cat; printf diagnostic >&2; exit 7"])
            .stdin(Stdio::from(pipes[0][0].take().unwrap()))
            .stdout(Stdio::from(pipes[1][1].take().unwrap()))
            .stderr(Stdio::from(pipes[2][1].take().unwrap()))
            .spawn()
            .unwrap();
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
            [local[0].as_fd(), local[1].as_fd(), local[2].as_fd()],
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
    }
}

fn child_pidfd(child: i32) -> io::Result<OwnedFd> {
    let pid = Pid::from_raw(child)
        .ok_or_else(|| io::Error::other("child pidfd: invalid child process"))?;
    pidfd_open(pid, PidfdFlags::empty())
        .map_err(|error| io::Error::other(format!("child pidfd: {error}")))
}

fn nonblocking(fd: BorrowedFd<'_>, get_operation: &str, set_operation: &str) -> io::Result<()> {
    let flags =
        fcntl_getfl(fd).map_err(|error| io::Error::other(format!("{get_operation}: {error}")))?;
    fcntl_setfl(fd, flags | OFlags::NONBLOCK)
        .map_err(|error| io::Error::other(format!("{set_operation}: {error}")))
}
