//! VM process ownership and QMP bring-up, shared by host implementations.
use crate::{qemu::VmConfig, qmp};
use gflux_manager_platform as platform;
use std::fs;
use std::io;
use std::path::PathBuf;
use std::process::Command;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

struct Runtime(PathBuf);
impl Runtime {
    fn new() -> io::Result<Self> {
        let nonce = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let path =
            std::env::temp_dir().join(format!("gflux-manager-{}-{nonce}", std::process::id()));
        let builder = fs::DirBuilder::new();
        #[cfg(unix)]
        let mut builder = builder;
        #[cfg(unix)]
        {
            use std::os::unix::fs::DirBuilderExt;
            builder.mode(0o700);
        }
        builder.create(&path)?;
        Ok(Self(path))
    }
}
impl Drop for Runtime {
    fn drop(&mut self) {
        let _ = fs::remove_dir(&self.0);
    }
}
pub fn boot(config: &VmConfig, platform: &dyn platform::Platform) -> io::Result<u8> {
    config
        .validate(platform)
        .map_err(|e| io::Error::new(io::ErrorKind::InvalidInput, e))?;
    platform.check_vm_support(config.accelerator)?;
    #[cfg(target_os = "linux")]
    gflux_manager_platform::vfio::preflight(&config.vfio)?;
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
    platform::process::install_signals()?;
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
        let mut monitor = qmp::Client::connect(endpoint)?;
        let threads = monitor.cpu_threads(config.cpus)?;
        for (index, cpu) in cpus.iter().enumerate() {
            platform.pin_thread(threads[&index], *cpu)?;
            eprintln!(
                "gflux-manager: pinned VM CPU {index} tid={} to host cpu{cpu}",
                threads[&index]
            );
        }
        monitor.resume()?;
    }
    loop {
        platform::process::interrupted()?;
        if let Some(status) = child.try_wait()? {
            return Ok(status.code().unwrap_or(1).clamp(0, 255) as u8);
        }
        std::thread::sleep(Duration::from_millis(10));
    }
}
