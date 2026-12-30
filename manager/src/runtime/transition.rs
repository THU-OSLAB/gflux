//! A short-lived peer takes over an interrupted lifecycle command. The
//! socket carries the same locked directory description, even across rename.
use std::fs::File;
use std::io::{self, IoSlice, IoSliceMut, Read, Write};
use std::mem::MaybeUninit;
use std::os::fd::{AsFd, OwnedFd};
use std::os::unix::net::UnixStream;
use std::os::unix::process::CommandExt;
use std::path::Path;
use std::process::{Child, Command, Stdio};

use rustix::net::{
    RecvAncillaryBuffer, RecvAncillaryMessage, RecvFlags, SendAncillaryBuffer,
    SendAncillaryMessage, SendFlags, recvmsg, send, sendmsg,
};

use super::state::error;
use crate::oci::StartNet;

/// Lifecycle command handed off to the recovery peer across the transition socket.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub(super) enum TransitionAction {
    Create = b'C',
    Start = b'S',
    Delete = b'D',
}

impl TransitionAction {
    /// Decode one wire action byte at the `__recover` boundary.
    pub(super) fn from_wire(byte: u8) -> io::Result<Self> {
        match byte {
            b'C' => Ok(Self::Create),
            b'S' => Ok(Self::Start),
            b'D' => Ok(Self::Delete),
            other => Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("invalid lifecycle transition action byte 0x{other:02x}"),
            )),
        }
    }
}

/// Active recovery peer guard; disarming on Drop signals normal CLI completion.
pub(super) struct Transition {
    _guard: File,
    channel: UnixStream,
    peer: Child,
}

impl Transition {
    /// Arm before external effects. Queue references before spawn so a
    /// delayed peer still owns the lock and the exact network namespace.
    pub(super) fn arm(
        dir: &Path,
        guard: File,
        action: TransitionAction,
        network: Option<&StartNet>,
    ) -> io::Result<Self> {
        let (channel, peer) = UnixStream::pair()?;
        let mut fds = vec![guard.as_fd()];
        if let Some(network) = network {
            fds.push(network.namespace_fd());
        }
        let mut space = [MaybeUninit::uninit(); rustix::cmsg_space!(ScmRights(2))];
        let mut control = SendAncillaryBuffer::new(&mut space);
        if !control.push(SendAncillaryMessage::ScmRights(&fds))
            || sendmsg(
                &channel,
                &[IoSlice::new(&[action as u8])],
                &mut control,
                SendFlags::NOSIGNAL,
            )? != 1
        {
            return Err(error("could not transfer lifecycle ownership"));
        }
        let count = fds.len() as u8;
        let peer = Command::new(std::env::current_exe()?)
            .arg("__recover")
            .arg(dir)
            .stdin(OwnedFd::from(peer))
            .stdout(Stdio::null())
            .process_group(0)
            .spawn()?;
        let mut transition = Self {
            _guard: guard,
            channel,
            peer,
        };
        // Confirm descriptor delivery before any mutation. The receiver
        // can lose descriptors if it runs out of file table entries.
        let mut received = [0];
        transition.channel.read_exact(&mut received)?;
        if received != [count] {
            return Err(error("incomplete lifecycle handoff"));
        }
        Ok(transition)
    }
}

impl Drop for Transition {
    fn drop(&mut self) {
        // All ordinary returns (including reported errors) leave recovery
        // to the caller. Only loss of the CLI without this byte transfers it.
        let _ = self.channel.write_all(&[1]);
        let _ = self.channel.shutdown(std::net::Shutdown::Write);
        let _ = self.peer.wait();
    }
}

/// Ownership transferred to the recovery peer when the CLI died mid-transition.
/// The original lock must stay held until recovery finishes.
pub(super) struct Interrupted {
    pub(super) guard: File,
    pub(super) action: TransitionAction,
    pub(super) namespace: Option<File>,
}

/// On normal completion the peer exits without inspecting container state.
pub(super) fn watch() -> io::Result<Option<Interrupted>> {
    let mut action = [0];
    let mut space = [MaybeUninit::uninit(); rustix::cmsg_space!(ScmRights(2))];
    let mut control = RecvAncillaryBuffer::new(&mut space);
    recvmsg(
        io::stdin(),
        &mut [IoSliceMut::new(&mut action)],
        &mut control,
        RecvFlags::CMSG_CLOEXEC,
    )?;
    let action = TransitionAction::from_wire(action[0])?;
    let mut messages = control.drain();
    let Some(RecvAncillaryMessage::ScmRights(mut fds)) = messages.next() else {
        return Err(error("missing lifecycle descriptors"));
    };
    let guard = File::from(fds.next().ok_or_else(|| error("missing lifecycle lock"))?);
    let namespace = fds.next().map(File::from);
    send(
        io::stdin(),
        &[1 + u8::from(namespace.is_some())],
        SendFlags::NOSIGNAL,
    )?;
    if io::stdin().read(&mut [0])? != 0 {
        return Ok(None);
    }
    Ok(Some(Interrupted {
        guard,
        action,
        namespace,
    }))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn transition_action_roundtrips_and_rejects_unknown_bytes() {
        for action in [
            TransitionAction::Create,
            TransitionAction::Start,
            TransitionAction::Delete,
        ] {
            assert_eq!(TransitionAction::from_wire(action as u8).unwrap(), action);
        }
        for bad in [0u8, b'c', b'X', 0xff] {
            let err = TransitionAction::from_wire(bad).unwrap_err();
            assert_eq!(err.kind(), io::ErrorKind::InvalidData);
        }
    }
}
