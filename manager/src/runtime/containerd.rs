//! Report guest memory-controller events to the containerd instance owning the shim.
use crate::platform::process::{OwnedChild, ProcessIdentity};
use prost::Message;
use std::env;
use std::fs::File;
use std::io::{self, Write};
use std::process::{Command, Stdio};
use std::time::Duration;

#[derive(Message)]
struct TaskOom {
    #[prost(string, tag = "1")]
    container_id: String,
}

/// The shim supplies the daemon address and namespace in the runtime environment.
/// A guest event carries no host address, namespace or container identifier.
pub(super) fn publish_oom(id: &str) -> io::Result<()> {
    let (Some(address), Some(namespace)) = (env::var_os("GRPC_ADDRESS"), env::var_os("NAMESPACE"))
    else {
        return Ok(());
    };
    let event = prost_types::Any {
        type_url: "containerd.events.TaskOOM".into(),
        value: TaskOom {
            container_id: id.into(),
        }
        .encode_to_vec(),
    };
    let (input, output) = rustix::pipe::pipe_with(rustix::pipe::PipeFlags::CLOEXEC)?;
    File::from(output).write_all(&event.encode_to_vec())?;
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
    ProcessIdentity::capture(child.id() as i32)?.wait_for_exit(Duration::from_secs(3))?;
    let status = child
        .try_wait()?
        .ok_or_else(|| io::Error::other("publisher has not exited"))?;
    if !status.success() {
        return Err(io::Error::other(format!("containerd publish: {status}")));
    }
    Ok(())
}
