//! Report guest memory-controller events to the containerd instance owning the shim.
use std::fs::File;
use std::io::{self, Write};
use std::process::{Command, Stdio};
use std::time::Duration;

use rustix::pipe::{PipeFlags, pipe_with};
use tokio::time::timeout;

use crate::platform::env::containerd_endpoint;
use crate::platform::process::OwnedChild;

const TASK_OOM_TYPE_URL: &str = "containerd.events.TaskOOM";

fn encode_varint(buf: &mut Vec<u8>, mut value: usize) {
    loop {
        let byte = (value & 0x7f) as u8;
        value >>= 7;
        if value == 0 {
            buf.push(byte);
            break;
        }
        buf.push(byte | 0x80);
    }
}

/// Encode one proto3 length-delimited field (`wire_type = 2`), omitting empty
/// default values to match `prost` / proto3 wire encoding.
fn encode_len_delimited(buf: &mut Vec<u8>, field_number: u32, bytes: &[u8]) {
    if bytes.is_empty() {
        return;
    }
    encode_varint(buf, ((field_number as usize) << 3) | 2);
    encode_varint(buf, bytes.len());
    buf.extend_from_slice(bytes);
}

/// Hand-encode `google.protobuf.Any { type_url: "containerd.events.TaskOOM",
/// value: TaskOOM { container_id: id } }`.
fn encode_task_oom(id: &str) -> Vec<u8> {
    let mut payload = Vec::new();
    encode_len_delimited(&mut payload, 1, id.as_bytes());
    let mut any = Vec::with_capacity(TASK_OOM_TYPE_URL.len() + payload.len() + 8);
    encode_len_delimited(&mut any, 1, TASK_OOM_TYPE_URL.as_bytes());
    encode_len_delimited(&mut any, 2, &payload);
    any
}

/// The shim supplies the daemon address and namespace in the runtime environment.
/// A guest event carries no host address, namespace or container identifier.
pub(super) async fn publish_oom(id: &str) -> io::Result<()> {
    let Some((address, namespace)) = containerd_endpoint() else {
        return Ok(());
    };
    let (input, output) = pipe_with(PipeFlags::CLOEXEC)?;
    File::from(output).write_all(&encode_task_oom(id))?;
    let mut command = Command::new("containerd");
    command
        .arg("--address")
        .arg(address)
        .args(["publish", "--namespace"])
        .arg(namespace)
        .args(["--topic", "/tasks/oom"])
        .stdin(File::from(input))
        .stdout(Stdio::null());
    let mut child = OwnedChild::spawn_container(&mut command)?;
    let status = match timeout(Duration::from_secs(3), child.wait_exit()).await {
        Ok(status) => status?,
        Err(_) => {
            child.stop().await;
            return Err(io::Error::other("containerd publish did not finish"));
        }
    };
    if !status.success() {
        return Err(io::Error::other(format!("containerd publish: {status}")));
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn encodes_task_oom_any_wire_bytes_for_empty_short_and_multibyte_varint_ids() {
        // Empty container_id: proto3 omits empty TaskOOM field 1 and empty Any.value field 2.
        let mut expected_empty = vec![0x0a, TASK_OOM_TYPE_URL.len() as u8];
        expected_empty.extend_from_slice(TASK_OOM_TYPE_URL.as_bytes());
        assert_eq!(encode_task_oom(""), expected_empty);

        // Short ID ("abc"): inner TaskOOM = [0x0a, 3, b'a', b'b', b'c'] (5 bytes).
        let mut expected_short = expected_empty.clone();
        expected_short.extend_from_slice(&[0x12, 5, 0x0a, 3, b'a', b'b', b'c']);
        assert_eq!(encode_task_oom("abc"), expected_short);

        // >127-byte ID (130 bytes): inner length varint = [0x82, 0x01],
        // outer Any.value length = 1 + 2 + 130 = 133 -> varint [0x85, 0x01].
        let long_id = "x".repeat(130);
        let mut expected_long = expected_empty;
        expected_long.extend_from_slice(&[0x12, 0x85, 0x01, 0x0a, 0x82, 0x01]);
        expected_long.extend_from_slice(long_id.as_bytes());
        assert_eq!(encode_task_oom(&long_id), expected_long);
    }
}
