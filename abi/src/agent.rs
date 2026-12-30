//! Exec agent channel: the guest device contract (`gflux/agent.h`) and the
//! records the runtime and the guest agent exchange on one connection per exec.
//!
//! The runtime sends `Request` first. The agent answers `Started` or `Failed`;
//! after `Started` the runtime sends input, signals and window sizes, and the
//! agent sends output until the final `Exit`.
use alloc::vec::Vec;

pub const DEVICE: &str = "/dev/gflux-agent";
/// `ioctl` on the device: accept one host connection, return its descriptor.
pub const ACCEPT: u32 = 0x4741;
/// Largest record on a connection, including the one-byte kind.
pub const MESSAGE_MAX: usize = 32768;
/// Largest payload of an `Input` or output record.
pub const DATA_MAX: usize = MESSAGE_MAX - 1;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Message<'a> {
    /// An encoded `launch::Launch` whose container fields are empty.
    Request(&'a [u8]),
    /// Start the member init for a published container.
    Member(&'a str),
    /// Select an existing member for the following exec request.
    Target(&'a str),
    Input(&'a [u8]),
    InputClosed,
    /// Kill the standalone workload while leaving its init alive to flush storage.
    KillWorkload,
    Signal(u8),
    Resize {
        width: u16,
        height: u16,
    },
    Started,
    /// The guest memory controller killed a process in this member.
    Oom,
    Stdout(&'a [u8]),
    Stderr(&'a [u8]),
    /// Shell-style status: the exit code, or 128 plus the terminating signal.
    Exit(u8),
    Failed(&'a str),
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Malformed;

const REQUEST: u8 = 1;
const MEMBER: u8 = 6;
const TARGET: u8 = 7;
const KILL_WORKLOAD: u8 = 8;
const INPUT: u8 = 2;
const INPUT_CLOSED: u8 = 3;
const SIGNAL: u8 = 4;
const RESIZE: u8 = 5;
const STARTED: u8 = 16;
const STDOUT: u8 = 17;
const STDERR: u8 = 18;
const EXIT: u8 = 19;
const FAILED: u8 = 20;
const OOM: u8 = 21;

/// A container ID used as one directory component on either side of the channel.
pub fn valid_id(id: &str) -> bool {
    !id.is_empty()
        && id.len() <= 255
        && id != "."
        && id != ".."
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b"-_.".contains(&b))
}

impl<'a> Message<'a> {
    /// Encode one record. Payloads are bounded by the caller: data records by
    /// `DATA_MAX`, requests and failures by `MESSAGE_MAX - 1`.
    pub fn encode(&self) -> Vec<u8> {
        let (kind, payload): (u8, &[u8]) = match self {
            Self::Member(id) => (MEMBER, id.as_bytes()),
            Self::Target(id) => (TARGET, id.as_bytes()),
            Self::Request(bytes) => (REQUEST, bytes),
            Self::Input(bytes) => (INPUT, bytes),
            Self::InputClosed => (INPUT_CLOSED, &[]),
            Self::KillWorkload => (KILL_WORKLOAD, &[]),
            Self::Signal(signal) => (SIGNAL, core::slice::from_ref(signal)),
            Self::Resize { width, height } => {
                let mut record = Vec::from([RESIZE]);
                record.extend_from_slice(&width.to_le_bytes());
                record.extend_from_slice(&height.to_le_bytes());
                return record;
            }
            Self::Started => (STARTED, &[]),
            Self::Oom => (OOM, &[]),
            Self::Stdout(bytes) => (STDOUT, bytes),
            Self::Stderr(bytes) => (STDERR, bytes),
            Self::Exit(status) => (EXIT, core::slice::from_ref(status)),
            Self::Failed(reason) => (FAILED, reason.as_bytes()),
        };
        debug_assert!(payload.len() < MESSAGE_MAX);
        let mut record = Vec::with_capacity(1 + payload.len());
        record.push(kind);
        record.extend_from_slice(payload);
        record
    }

    pub fn decode(record: &'a [u8]) -> Result<Self, Malformed> {
        let (&kind, payload) = record.split_first().ok_or(Malformed)?;
        Ok(match (kind, payload) {
            (MEMBER | TARGET, bytes) => {
                let id = core::str::from_utf8(bytes).map_err(|_| Malformed)?;
                if !valid_id(id) {
                    return Err(Malformed);
                }
                if kind == TARGET {
                    Self::Target(id)
                } else {
                    Self::Member(id)
                }
            }
            (REQUEST, bytes) => Self::Request(bytes),
            (INPUT, bytes) => Self::Input(bytes),
            (INPUT_CLOSED, []) => Self::InputClosed,
            (KILL_WORKLOAD, []) => Self::KillWorkload,
            (SIGNAL, &[signal]) => Self::Signal(signal),
            (RESIZE, &[w0, w1, h0, h1]) => Self::Resize {
                width: u16::from_le_bytes([w0, w1]),
                height: u16::from_le_bytes([h0, h1]),
            },
            (STARTED, []) => Self::Started,
            (OOM, []) => Self::Oom,
            (STDOUT, bytes) => Self::Stdout(bytes),
            (STDERR, bytes) => Self::Stderr(bytes),
            (EXIT, &[status]) => Self::Exit(status),
            (FAILED, bytes) => Self::Failed(core::str::from_utf8(bytes).map_err(|_| Malformed)?),
            _ => return Err(Malformed),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn records_round_trip_and_reject_bad_shapes() {
        for message in [
            Message::Request(br#"{"cwd":"/","argv":["/bin/true"]}"#),
            Message::Member("worker"),
            Message::Target("worker"),
            Message::Input(b"abc"),
            Message::InputClosed,
            Message::KillWorkload,
            Message::Signal(37),
            Message::Resize {
                width: 108,
                height: 43,
            },
            Message::Started,
            Message::Oom,
            Message::Stdout(b"out"),
            Message::Stderr(b""),
            Message::Exit(130),
            Message::Failed("exec failed"),
        ] {
            assert_eq!(Message::decode(&message.encode()), Ok(message));
        }
        for bad in [
            &[][..],
            &[SIGNAL],
            &[RESIZE, 1, 2, 3],
            &[EXIT, 1, 2],
            &[99],
            &[FAILED, 0xff],
            &[MEMBER, b'.', b'.'],
        ] {
            assert_eq!(Message::decode(bad), Err(Malformed));
        }
    }
}
