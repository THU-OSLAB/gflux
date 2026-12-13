//! QEMU orchestration for the uos VM launch path.
use std::fs;
use std::future::pending;
use std::io;
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, ExitStatus, Stdio};
use std::time::Duration;

use platform::console::{stdio, terminal};
use platform::process::{OwnedChild, Signal, Signals};
use platform::{Watcher, exports, vfio};
use tokio::select;
use tokio::time::{Instant, sleep_until};
use vm::boot::boot;
use vm::qemu::VmConfig;
use vm::qmp::{self, Endpoint};

use crate::launch::linux;
use crate::oci;

// One VM CPU runs the uos sidecar; at least one more runs the guest kernel.
const MIN_APPLICATION_CPUS: usize = 2;
const DEFAULT_OCI_IMAGE: &str = "build/gflux-oci.iso";
struct QemuConfig {
    vm: VmConfig,
    hostfs: Option<exports::Manifest>,
    virtiofsd: PathBuf,
}
impl QemuConfig {
    fn parse(args: Vec<String>) -> Result<Self, String> {
        let mut config = Self {
            vm: VmConfig::default(),
            hostfs: None,
            virtiofsd: "virtiofsd".into(),
        };
        let mut iter = args.into_iter();
        while let Some(option) = iter.next() {
            let value = iter
                .next()
                .ok_or_else(|| format!("missing value for {option}"))?;
            if config.vm.set_option(&option, value.clone())? {
                continue;
            }
            match option.as_str() {
                "--hostfs" => {
                    let mut manifest =
                        exports::Manifest::load(Path::new(&value)).map_err(|e| e.to_string())?;
                    for export in &mut manifest.exports {
                        export.source = oci::admission::authorized_source(&export.source)
                            .map_err(|e| e.to_string())?;
                    }
                    config.hostfs = Some(manifest);
                }
                "--virtiofsd" => config.virtiofsd = value.into(),
                _ => return Err(format!("unknown option {option:?}")),
            }
        }
        config.vm.validate()?;
        if let Some(manifest) = &config.hostfs {
            manifest
                .check_cpus(config.vm.host_cpus.as_deref())
                .map_err(|e| e.to_string())?;
        }
        Ok(config)
    }
    fn qemu_args(
        &self,
        monitor: Option<&str>,
        console_log: Option<&Path>,
        console_socket: Option<&str>,
    ) -> Vec<String> {
        let console = console_socket.map(str::to_owned).or_else(|| {
            console_log.map(|p| format!("file,id=gflux-stdio,path={},append=on", p.display()))
        });
        self.vm.args(console.as_deref(), monitor)
    }
}

pub fn print_command(args: Vec<String>) -> ExitCode {
    match QemuConfig::parse(args) {
        Ok(config) => {
            if config.vm.console_log.is_some() {
                eprintln!("gflux-manager: --console-log requires run-bundle with terminal=false");
                return ExitCode::from(2);
            }
            if config.hostfs.is_some() {
                eprintln!(
                    "gflux-manager: hostfs requires run-uos to supervise export daemons; no standalone QEMU command"
                );
                return ExitCode::from(2);
            }
            let mut argv = vec![config.vm.qemu.display().to_string()];
            argv.extend(config.qemu_args(None, None, None));
            println!("{}", platform::display_command(&argv));
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::from(2)
        }
    }
}

pub async fn run(args: Vec<String>) -> ExitCode {
    let config = match QemuConfig::parse(args) {
        Ok(config) => config,
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            return ExitCode::from(2);
        }
    };
    if !config.vm.image.is_file() {
        eprintln!(
            "gflux-manager: image not found: {}",
            config.vm.image.display()
        );
        return ExitCode::FAILURE;
    }

    match match &config.hostfs {
        None => boot(&config.vm).await,
        Some(manifest) => run_qemu(&config, manifest, None).await,
    } {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::FAILURE
        }
    }
}

pub async fn run_bundle(mut args: Vec<String>) -> ExitCode {
    if let Some(index) = (0..args.len())
        .step_by(2)
        .find(|index| args[*index] == "--host")
    {
        let Some(host) = args.get(index + 1) else {
            eprintln!("gflux-manager: missing --host value");
            return ExitCode::from(2);
        };
        match host.as_str() {
            "linux" => {
                args.drain(index..index + 2);
                return match linux::supervise(args, None).await {
                    Ok(code) => ExitCode::from(code),
                    Err(error) => {
                        eprintln!("gflux-manager: {error}");
                        ExitCode::FAILURE
                    }
                };
            }
            "uos" => {
                args.drain(index..index + 2);
            }
            _ => {
                eprintln!("gflux-manager: --host expects linux or uos");
                return ExitCode::from(2);
            }
        }
    }
    let result: io::Result<u8> = async {
        let mut common = Vec::new();
        let mut bundle = None;
        let mut host_cpu = None;
        let mut args = args.into_iter();
        while let Some(option) = args.next() {
            let value = args.next().ok_or_else(|| {
                io::Error::new(
                    io::ErrorKind::InvalidInput,
                    format!("missing value for {option}"),
                )
            })?;
            match option.as_str() {
                "--bundle" => bundle = Some(PathBuf::from(value)),
                "--host-cpu" => {
                    host_cpu = Some(value.parse::<usize>().map_err(|_| {
                        io::Error::new(io::ErrorKind::InvalidInput, "invalid virtiofsd CPU")
                    })?)
                }
                "--hostfs" => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidInput,
                        "run-bundle derives authorized exports from OCI; --hostfs is not accepted",
                    ));
                }
                _ => common.extend([option, value]),
            }
        }
        let bundle = bundle
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidInput, "--bundle is required"))?;
        if !common.iter().any(|arg| arg == "--cpus") {
            common.extend(["--cpus".into(), MIN_APPLICATION_CPUS.to_string()]);
        }
        if !common.iter().any(|arg| arg == "--image") {
            common.extend(["--image".into(), DEFAULT_OCI_IMAGE.into()]);
        }
        let mut config = QemuConfig::parse(common)
            .map_err(|error| io::Error::new(io::ErrorKind::InvalidInput, error))?;
        if config.vm.cpus < MIN_APPLICATION_CPUS {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "guest application boot requires one VM CPU for the sidecar and one for the guest",
            ));
        }
        if !config.vm.image.is_file() {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                "OCI bootstrap image not found",
            ));
        }
        let prepared = oci::prepare(&bundle, host_cpu)?;
        prepared
            .manifest
            .check_cpus(config.vm.host_cpus.as_deref())?;
        config.hostfs = Some(prepared.manifest.clone());
        if prepared.terminal {
            eprintln!(
                "gflux-manager: OCI control {}",
                prepared.directory.display()
            );
        }
        run_qemu(&config, &prepared.manifest, Some(&prepared)).await
    }
    .await;
    match result {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::FAILURE
        }
    }
}

enum Console {
    Stdio(stdio::Bridge),
    Terminal(terminal::Bridge),
}

impl Console {
    fn qemu_args(&self) -> Vec<String> {
        match self {
            Self::Stdio(session) => session.qemu_args(),
            Self::Terminal(session) => session.qemu_args(),
        }
    }

    async fn connect(&mut self, child: &mut OwnedChild) -> io::Result<()> {
        match self {
            Self::Stdio(session) => session.connect(child).await,
            Self::Terminal(session) => session.connect(child).await,
        }
    }

    async fn pump(&mut self) -> io::Result<()> {
        match self {
            Self::Stdio(session) => session.pump().await,
            Self::Terminal(session) => session.pump().await,
        }
    }

    fn signal(&mut self, signal: i32) -> io::Result<()> {
        match self {
            Self::Stdio(session) => session.signal(signal),
            Self::Terminal(session) => session.signal(signal),
        }
    }
}

enum Event {
    Console(io::Result<()>),
    Control(io::Result<()>),
    Signal(io::Result<Signal>),
    Exit(io::Result<ExitStatus>),
    Deadline,
}

async fn run_qemu(
    config: &QemuConfig,
    manifest: &exports::Manifest,
    bundle: Option<&oci::Prepared>,
) -> io::Result<u8> {
    vfio::preflight(&config.vm.vfio)?;
    let mut signals = Signals::new()?;
    let pipe_stdio = bundle.is_some_and(|bundle| !bundle.terminal);
    if !pipe_stdio && config.vm.console_log.is_some() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "--console-log requires a non-terminal OCI bundle",
        ));
    }
    // Declare the export session before QEMU so unwinding always reaps the VM first.
    let mut storage_session =
        exports::VirtiofsSession::start(manifest, &config.virtiofsd, pipe_stdio).await?;
    let console_log = pipe_stdio.then(|| {
        config
            .vm
            .console_log
            .clone()
            .unwrap_or_else(|| storage_session.runtime().join("console.log"))
    });
    if let Some(path) = &console_log {
        fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(path)?;
    }
    let mut console = if pipe_stdio {
        Some(Console::Stdio(stdio::Bridge::new(
            storage_session.runtime(),
        )?))
    } else if bundle.is_some_and(|bundle| bundle.terminal) {
        Some(Console::Terminal(terminal::Bridge::new(
            storage_session.runtime(),
        )?))
    } else {
        None
    };
    let endpoint = config
        .vm
        .host_cpus
        .as_ref()
        .map(|_| Endpoint::allocate(storage_session.runtime()))
        .transpose()?;
    let monitor = endpoint.as_ref().map(Endpoint::qemu_arg);
    let mut command = Command::new(&config.vm.qemu);
    let serial = match console.as_ref() {
        Some(Console::Terminal(session)) => Some(session.serial_chardev()),
        _ => None,
    };
    command.args(config.qemu_args(
        monitor.as_deref(),
        console_log.as_deref(),
        serial.as_deref(),
    ));
    command.args(storage_session.qemu_args(&config.vm.memory));
    if let Some(console) = &console {
        command.args(console.qemu_args());
    }
    if console.is_some() {
        command.stdin(Stdio::null()).stdout(Stdio::null());
        command.stderr(fs::File::create(
            storage_session.runtime().join("qemu.log"),
        )?);
    }
    if let Some(cpu) = manifest.host_cpu {
        // QEMU emulator/I/O threads remain off CPUs assigned to VM threads. Paused
        // VM CPU threads are repinned individually before the first instruction.
        // SAFETY: the hook runs in the forked child before exec and only sets
        // its CPU affinity with a plain syscall.
        unsafe {
            command.pre_exec(move || set_affinity(0, cpu));
        }
    }
    // OCI terminal ownership stays in the supervisor. A host PTY hangup
    // must reach guest Linux before QEMU is stopped and its result is lost.
    let group = matches!(console, Some(Console::Terminal(_)));
    let mut child = OwnedChild::spawn(&mut command, group)?;
    let setup = async {
        if let Some(console) = &mut console {
            console.connect(&mut child).await?;
        }
        if let (Some(host_cpus), Some(endpoint)) = (&config.vm.host_cpus, &endpoint) {
            qmp::pin_and_resume(endpoint, config.vm.cpus, host_cpus, pipe_stdio).await?;
        }
        Ok::<(), io::Error>(())
    }
    .await;
    if let Err(error) = setup {
        child.stop().await;
        storage_session.shutdown().await;
        return Err(io::Error::new(
            error.kind(),
            format!(
                "{error}; diagnostics: {}",
                storage_session.runtime().display()
            ),
        ));
    }
    let control = bundle.map(|bundle| bundle.directory.as_path());
    let watch = match control {
        Some(directory) => Some(Watcher::new(&[directory])?),
        None => None,
    };
    let started = Instant::now();
    let mut signal_deadline: Option<Instant> = None;
    let result = loop {
        if let Some(bundle) = bundle {
            if let Some(error) = bundle.failure()? {
                break Err(io::Error::other(format!(
                    "guest init failed: {}",
                    error.trim_end()
                )));
            }
            if let Some(status) = bundle.result()? {
                let wait = match console.as_ref() {
                    Some(Console::Stdio(session)) if !session.outputs_done() => {
                        break Err(io::Error::other(
                            "guest result arrived before stdio drain acknowledgement",
                        ));
                    }
                    Some(Console::Terminal(session)) => session.output_pending()?,
                    _ => false,
                };
                if !wait {
                    break Ok(status);
                }
            }
        }
        if console.as_ref().is_some_and(
            |console| matches!(console, Console::Terminal(session) if session.hung_up()),
        ) && signal_deadline.is_none()
        {
            signal_deadline = Some(Instant::now() + Duration::from_secs(5));
        }
        storage_session.check()?;
        let bootstrap_deadline = bundle
            .filter(|bundle| !bundle.directory.join("started").is_file())
            .map(|_| started + Duration::from_secs(30));
        let wake = match (signal_deadline, bootstrap_deadline) {
            (Some(a), Some(b)) => Some(a.min(b)),
            (a, b) => a.or(b),
        };
        let event = {
            let pump = async {
                match console.as_mut() {
                    Some(console) => console.pump().await,
                    None => pending().await,
                }
            };
            let changed = async {
                match &watch {
                    Some(watch) => watch.changed().await,
                    None => pending().await,
                }
            };
            let timer = async {
                match wake {
                    Some(deadline) => sleep_until(deadline).await,
                    None => pending().await,
                }
            };
            select! {
                result = pump => Event::Console(result),
                result = changed => Event::Control(result),
                signal = signals.next() => Event::Signal(signal),
                status = child.wait_exit() => Event::Exit(status),
                _ = timer => Event::Deadline,
            }
        };
        match event {
            Event::Console(result) => result?,
            Event::Control(result) => result?,
            Event::Exit(status) => {
                let status = status?;
                if let Some(bundle) = bundle {
                    if let Some(code) = bundle.result()?
                        && !bundle.directory.join("failed").is_file()
                        && console.as_ref().is_none_or(|console| match console {
                            Console::Stdio(session) => session.outputs_done(),
                            Console::Terminal(_) => true,
                        })
                    {
                        break Ok(code);
                    }
                    break Err(io::Error::other(format!(
                        "VM exited before a drained OCI result: {status}"
                    )));
                }
                break Ok(status.code().unwrap_or(1).clamp(0, u8::MAX as i32) as u8);
            }
            Event::Signal(result) => {
                let signal = result?;
                if signal == Signal::WINCH {
                    if let Some(Console::Terminal(session)) = console.as_mut() {
                        session.resize()?;
                    }
                } else if let Some(console) = console.as_mut() {
                    if signal == Signal::HUP
                        && matches!(console, Console::Terminal(session) if session.hung_up())
                    {
                        continue;
                    }
                    if signal_deadline.is_some() {
                        break Err(io::Error::new(
                            io::ErrorKind::Interrupted,
                            "repeated supervisor signal",
                        ));
                    }
                    console.signal(signal.as_raw())?;
                    signal_deadline = Some(Instant::now() + Duration::from_secs(5));
                } else {
                    break Err(io::Error::new(
                        io::ErrorKind::Interrupted,
                        format!("supervisor received signal {}", signal.as_raw()),
                    ));
                }
            }
            Event::Deadline => {
                let now = Instant::now();
                if signal_deadline.is_some_and(|deadline| now >= deadline) {
                    break Err(io::Error::new(
                        io::ErrorKind::Interrupted,
                        "application did not exit after forwarded signal",
                    ));
                }
                if let Some(bundle) = bundle
                    && now >= started + Duration::from_secs(30)
                    && !bundle.directory.join("started").is_file()
                {
                    break Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "guest OCI bootstrap did not start the application",
                    ));
                }
            }
        }
    };
    // Export daemon failure is fail-stop, not a fictitious DMA reset completion.
    child.stop().await;
    storage_session.shutdown().await;
    if let Some(path) = &console_log
        && let Err(error) = &result
    {
        eprintln!("gflux-manager: {error}; console log: {}", path.display());
    }
    result
}

fn set_affinity(tid: i32, cpu: usize) -> io::Result<()> {
    let tid = u32::try_from(tid)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "negative thread ID"))?;
    platform::pin_thread(tid, cpu)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn host_cpu_count_must_match_vm_cpu_count() {
        let result = QemuConfig::parse(vec![
            "--cpus".into(),
            "2".into(),
            "--host-cpus".into(),
            "4-6".into(),
        ]);
        assert!(result.is_err());
    }
}
