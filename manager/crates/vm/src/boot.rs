//! VM process ownership and QMP bring-up, shared by host implementations.
use std::fs::{self, DirBuilder};
use std::io;
use std::os::unix::fs::DirBuilderExt;
use std::path::PathBuf;
use std::process::Command;
use std::time::{SystemTime, UNIX_EPOCH};
use std::{env, process};

use crate::qemu::VmConfig;
use crate::qmp;

struct Runtime(PathBuf);
impl Runtime {
    fn new() -> io::Result<Self> {
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path = env::temp_dir().join(format!("gflux-manager-{}-{nonce}", process::id()));
        let mut builder = DirBuilder::new();
        builder.mode(0o700);
        builder.create(&path)?;
        Ok(Self(path))
    }
}
impl Drop for Runtime {
    fn drop(&mut self) {
        let _ = fs::remove_dir(&self.0);
    }
}
pub async fn boot(config: &VmConfig, platform: &dyn platform::Platform) -> io::Result<u8> {
    config
        .validate(platform)
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?;
    platform.check_vm_support(config.accelerator)?;
    #[cfg(target_os = "linux")]
    platform::vfio::preflight(&config.vfio)?;
    if !config.image.is_file() {
        return Err(io::Error::new(
            io::ErrorKind::NotFound,
            "guest ISO not found",
        ));
    }
    if config.console_log.is_some() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "--console-log requires run-bundle with terminal=false",
        ));
    }
    let mut signals = platform::process::Signals::new()?;
    let runtime = Runtime::new()?;
    let endpoint = config
        .host_cpus
        .as_ref()
        .map(|_| qmp::Endpoint::allocate(&runtime.0))
        .transpose()?;
    let monitor = endpoint.as_ref().map(qmp::Endpoint::qemu_arg);
    let mut command = Command::new(&config.qemu);
    command.args(config.args(None, monitor.as_deref()));
    let mut child = platform.spawn(&mut command, false)?;
    if let (Some(cpus), Some(endpoint)) = (&config.host_cpus, &endpoint) {
        let mut monitor = qmp::Client::connect(endpoint).await?;
        let threads = monitor.cpu_threads(config.cpus).await?;
        for (index, cpu) in cpus.iter().enumerate() {
            platform.pin_thread(threads[&index], *cpu)?;
            eprintln!(
                "gflux-manager: pinned VM CPU {index} tid={} to host cpu{cpu}",
                threads[&index]
            );
        }
        monitor.resume().await?;
    }
    loop {
        tokio::select! {
            signal = signals.next() => {
                let signal = signal?;
                return Err(io::Error::new(
                    io::ErrorKind::Interrupted,
                    format!("supervisor received signal {signal:?}"),
                ));
            }
            status = child.wait_exit() => {
                let status = status?;
                return Ok(status.code().unwrap_or(1).clamp(0, 255) as u8);
            }
        }
    }
}
