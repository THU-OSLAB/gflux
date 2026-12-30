//! Linux PTY handoff for an OCI console socket.
use rustix::net::{SendAncillaryBuffer, SendAncillaryMessage, SendFlags, sendmsg};
use rustix::pty::{OpenptFlags, grantpt, ioctl_tiocgptpeer, openpt, unlockpt};
use rustix::termios::{OptionalActions, Winsize, tcgetattr, tcsetattr, tcsetwinsize};
use std::io::{self, IoSlice};
use std::mem::MaybeUninit;
use std::os::fd::{AsFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::path::Path;
use std::process::Command;

/// Attach all three host process streams to a raw PTY and pass its master to the shim.
/// The guest terminal owns echo and line editing.
pub(crate) fn attach(
    command: &mut Command,
    socket: &Path,
    width: u16,
    height: u16,
) -> io::Result<()> {
    let slave = open(socket, width, height)?;
    command
        .stdin(slave.try_clone()?)
        .stdout(slave.try_clone()?)
        .stderr(slave);
    Ok(())
}

/// Open a raw PTY of the given size, pass its master to the shim's console
/// socket and return the slave.
pub(crate) fn open(socket: &Path, width: u16, height: u16) -> io::Result<OwnedFd> {
    let flags = OpenptFlags::RDWR | OpenptFlags::NOCTTY | OpenptFlags::CLOEXEC;
    let master = openpt(flags)?;
    grantpt(&master)?;
    unlockpt(&master)?;
    let slave = ioctl_tiocgptpeer(&master, flags)?;
    let mut attributes = tcgetattr(&slave)?;
    attributes.make_raw();
    tcsetattr(&slave, OptionalActions::Now, &attributes)?;
    tcsetwinsize(
        &slave,
        Winsize {
            ws_row: height,
            ws_col: width,
            ws_xpixel: 0,
            ws_ypixel: 0,
        },
    )?;

    let stream = UnixStream::connect(socket)?;
    let mut space = [MaybeUninit::uninit(); rustix::cmsg_space!(ScmRights(1))];
    let mut control = SendAncillaryBuffer::new(&mut space);
    let fds = [master.as_fd()];
    if !control.push(SendAncillaryMessage::ScmRights(&fds)) {
        return Err(io::Error::other(
            "could not encode console master descriptor",
        ));
    }
    let name = b"/dev/ptmx";
    let sent = sendmsg(
        &stream,
        &[IoSlice::new(name)],
        &mut control,
        SendFlags::NOSIGNAL,
    )?;
    if sent != name.len() {
        return Err(io::Error::new(
            io::ErrorKind::WriteZero,
            "short console socket message",
        ));
    }
    Ok(slave)
}
