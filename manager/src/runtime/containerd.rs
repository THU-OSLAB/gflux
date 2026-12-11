//! Report guest memory-controller events to the containerd instance owning the shim.
use std::env;
use std::fs::File;
use std::io::{self, Write};
use std::process::{Command, Stdio};
use std::time::Duration;

use platform::process::{ManagedProcess, OwnedChild};
use prost::Message;
use rustix::pipe::{PipeFlags, pipe_with};
use tokio::time::timeout;

#[derive(Message)]
struct TaskOom {
    #[prost(string, tag = "1")]
    container_id: String,
}

/// The shim supplies the daemon address and namespace in the runtime environment.
/// A guest event carries no host address, namespace or container identifier.
pub(super) async fn publish_oom(id: &str) -> io::Result<()> {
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
    let (input, output) = pipe_with(PipeFlags::CLOEXEC)?;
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
