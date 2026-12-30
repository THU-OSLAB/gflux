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

/// Relay stdin to the workload and stdout/stderr back to the bootstrap
/// streams. After exit, stop reading input but drain both output pipes.
pub fn relay_and_wait(
    child: i32,
    streams: [BorrowedFd<'_>; 3],
    pipes: [OwnedFd; 3],
) -> io::Result<i32> {
    let pidfd = child_pidfd(child)?;
    for fd in streams.into_iter().chain(pipes.iter().map(AsFd::as_fd)) {
        let flags = fcntl_getfl(fd)?;
        fcntl_setfl(fd, flags | OFlags::NONBLOCK)?;
    }
    let mut pipes = pipes.map(Some);
    let mut buffers = [[0u8; 4096]; 3];
    let mut pending = [0..0, 0..0, 0..0];
    let mut status = None;
    while status.is_none() || pipes[1].is_some() || pipes[2].is_some() {
        // Poll the pidfd first so exit wins over simultaneous stdin. A stream
        // with buffered data watches its target until all pending bytes drain.
        let mut descriptors: [_; 4] = std::array::from_fn(|_| PollFd::new(&pidfd, PollFlags::IN));
        let mut actions = [Action::Child; 4];
        let mut count = usize::from(status.is_none());
        for (index, pipe) in pipes.iter().enumerate() {
            let Some(pipe) = pipe else { continue };
            let (source, target) = if index == 0 {
                (streams[index], pipe.as_fd())
            } else {
                (pipe.as_fd(), streams[index])
            };
            let (fd, events, action) = if pending[index].is_empty() {
                (source, PollFlags::IN, Action::Source(index))
            } else {
                (target, PollFlags::OUT, Action::Target(index))
            };
            descriptors[count] = PollFd::from_borrowed_fd(fd, events);
            actions[count] = action;
            count += 1;
        }
        wait(&mut descriptors[..count])?;
        // PollFd borrows the pipe until the batch has been consumed.
        let mut close = [false; 3];
        for (fd, action) in descriptors.into_iter().zip(actions).take(count) {
            if fd.revents().is_empty() {
                continue;
            }
            match action {
                Action::Source(0) | Action::Target(0) if status.is_some() => continue,
                Action::Source(index) => match rustix::io::read(&fd, &mut buffers[index]) {
                    Ok(0) => close[index] = true,
                    Ok(count) => pending[index] = 0..count,
                    Err(Errno::IO) if index == 0 => close[index] = true,
                    Err(Errno::INTR | Errno::AGAIN) => {}
                    Err(error) => return Err(error.into()),
                },
                Action::Target(index) => {
                    let bytes = &buffers[index][pending[index].clone()];
                    match rustix::io::write(&fd, bytes) {
                        Ok(0) => return Err(io::ErrorKind::WriteZero.into()),
                        Ok(count) => pending[index].start += count,
                        Err(Errno::PIPE) => close[index] = true,
                        Err(Errno::INTR | Errno::AGAIN) => {}
                        Err(error) => return Err(error.into()),
                    }
                }
                Action::Child => {
                    status = Some(reaper::reap(child)?);
                    close[0] = true;
                }
            }
        }
        for (pipe, close) in pipes.iter_mut().zip(close) {
            if close {
                *pipe = None;
            }
        }
    }
    Ok(status.unwrap())
}

fn child_pidfd(child: i32) -> io::Result<OwnedFd> {
    let pid = Pid::from_raw(child)
        .ok_or_else(|| io::Error::other("child pidfd: invalid child process"))?;
    pidfd_open(pid, PidfdFlags::empty())
        .map_err(|error| io::Error::other(format!("child pidfd: {error}")))
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};
    use std::os::fd::AsFd;
    use std::os::unix::net::UnixStream;
    use std::process::Command;

    #[test]
    fn exit_drains_both_outputs_without_waiting_for_input_eof() {
        let (pipes, [stdin, stdout, stderr]) = crate::stdio::pipe_ends().unwrap();
        let mut child = Command::new("sh")
            .args(["-c", "printf last; printf error >&2; exit 9"])
            .stdin(stdin)
            .stdout(stdout)
            .stderr(stderr)
            .spawn()
            .unwrap();
        let pid = child.id() as i32;
        let done = child_pidfd(pid).unwrap();
        wait(&mut [PollFd::new(&done, PollFlags::IN)]).unwrap();

        let (mut input, mut sender) = UnixStream::pair().unwrap();
        sender.write_all(b"unread").unwrap();
        let (output, mut out) = UnixStream::pair().unwrap();
        let (error, mut err) = UnixStream::pair().unwrap();
        let status =
            relay_and_wait(pid, [input.as_fd(), output.as_fd(), error.as_fd()], pipes).unwrap();
        assert_eq!(child.wait().unwrap_err().raw_os_error(), Some(libc::ECHILD));
        assert!(libc::WIFEXITED(status));
        assert_eq!(libc::WEXITSTATUS(status), 9);
        let mut retained = [0; 6];
        input.read_exact(&mut retained).unwrap();
        assert_eq!(&retained, b"unread");
        drop((output, error));
        assert_eq!(std::io::read_to_string(&mut out).unwrap(), "last");
        assert_eq!(std::io::read_to_string(&mut err).unwrap(), "error");
    }

    #[test]
    fn bootstrap_streams_keep_pipe_semantics_and_drain_large_outputs() {
        let (pipes, [stdin, stdout, stderr]) = crate::stdio::pipe_ends().unwrap();
        let mut child = Command::new("sh")
            .args(["-c", "test ! -t 0 && cat; printf diagnostic >&2; exit 7"])
            .stdin(stdin)
            .stdout(stdout)
            .stderr(stderr)
            .spawn()
            .unwrap();
        let mut local = Vec::new();
        let mut remote = Vec::new();
        for _ in 0..3 {
            let (left, right) = UnixStream::pair().unwrap();
            local.push(left);
            remote.push(right);
        }
        // Exceed both the pipe and socket buffers, with a partial final chunk.
        let mut sender = remote.remove(0);
        let writer = std::thread::spawn(move || {
            let payload: Vec<_> = (0..1_048_577).map(|i| (i % 251) as u8).collect();
            sender.write_all(&payload).unwrap();
            sender.shutdown(std::net::Shutdown::Write).unwrap();
            payload
        });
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
        let status = relay_and_wait(
            child.id() as _,
            [local[0].as_fd(), local[1].as_fd(), local[2].as_fd()],
            pipes,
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
        assert_eq!(bytes[0], writer.join().unwrap());
        assert_eq!(bytes[1], b"diagnostic");
    }
}
