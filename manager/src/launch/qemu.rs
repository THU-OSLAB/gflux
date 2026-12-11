//! QEMU orchestration for the uos VM launch path.
use std::fs;
use std::future::pending;
use std::io;
use std::os::unix::fs::OpenOptionsExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, ExitStatus, Stdio};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use platform::console::{StdioSession, TerminalSession};
use platform::exports::{StorageRequest, StorageSession};
use platform::process::{ManagedProcess, OwnedChild, Signal, Signals};
use platform::{Watcher, exports, vfio};
use tokio::select;
use tokio::time::{Instant, sleep_until};
use vm::boot::boot;
use vm::qemu::VmConfig;
#[cfg(test)]
use vm::qemu::parse_cpu_list;
use vm::qmp::{Client, Endpoint};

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
            vm: VmConfig::new(platform::current()),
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
        config.vm.validate(platform::current())?;
        if let Some(manifest) = &config.hostfs {
            manifest
                .check_cpus(config.vm.host_cpus.as_deref())
                .map_err(|e| e.to_string())?;
        }
        Ok(config)
    }
    fn qemu_args(
        &self,
        monitor: Option<&Path>,
        console_log: Option<&Path>,
        console_socket: Option<&str>,
    ) -> Vec<String> {
        let console = console_socket.map(str::to_owned).or_else(|| {
            console_log.map(|p| format!("file,id=gflux-stdio,path={},append=on", p.display()))
        });
        let monitor = monitor.map(|p| format!("unix:{},server=on,wait=off", p.display()));
        self.vm.args(console.as_deref(), monitor.as_deref())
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

    match if config.hostfs.is_none() {
        boot(&config.vm, platform::current()).await
    } else {
        run_qemu(&config, None).await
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
                return match linux::run_bundle(args).await {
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
        run_qemu(&config, Some(&prepared)).await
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
    Stdio(Box<dyn StdioSession>),
    Terminal(Box<dyn TerminalSession>),
}

impl Console {
    fn qemu_args(&self) -> Vec<String> {
        match self {
            Self::Stdio(session) => session.qemu_args(),
            Self::Terminal(session) => session.qemu_args(),
        }
    }
    fn serial_chardev(&self) -> Option<String> {
        match self {
            Self::Stdio(_) => None,
            Self::Terminal(session) => Some(session.serial_chardev()),
        }
    }
    async fn connect(&mut self, child: &mut dyn ManagedProcess) -> io::Result<()> {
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
    fn hung_up(&self) -> bool {
        matches!(self, Self::Terminal(session) if session.hung_up())
    }
    fn resize(&mut self) -> io::Result<()> {
        match self {
            Self::Terminal(session) => session.resize(),
            Self::Stdio(_) => Ok(()),
        }
    }
    fn stdio_done(&self) -> bool {
        match self {
            Self::Stdio(session) => session.outputs_done(),
            Self::Terminal(_) => true,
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

async fn run_qemu(config: &QemuConfig, bundle: Option<&oci::Prepared>) -> io::Result<u8> {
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
    let mut storage_session: Option<Box<dyn StorageSession>> = match &config.hostfs {
        Some(manifest) => {
            let provider = platform::current().storage_provider().ok_or_else(|| {
                io::Error::new(
                    io::ErrorKind::Unsupported,
                    "host storage provider unavailable",
                )
            })?;
            Some(
                provider
                    .start(StorageRequest {
                        exports: &manifest.exports,
                        host_cpu: manifest.host_cpu,
                        executable: &config.virtiofsd,
                        quiet: pipe_stdio,
                    })
                    .await?,
            )
        }
        None => None,
    };
    let console_log = pipe_stdio.then(|| {
        config.vm.console_log.clone().unwrap_or_else(|| {
            storage_session
                .as_ref()
                .unwrap()
                .runtime()
                .join("console.log")
        })
    });
    if let Some(path) = &console_log {
        fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(path)?;
    }
    let console_provider = platform::current().console_provider().ok_or_else(|| {
        io::Error::new(
            io::ErrorKind::Unsupported,
            "host console provider unavailable",
        )
    })?;
    let mut console = if pipe_stdio {
        let runtime = storage_session.as_ref().unwrap().runtime();
        Some(Console::Stdio(console_provider.stdio(runtime)?))
    } else if bundle.is_some_and(|bundle| bundle.terminal) {
        let runtime = storage_session.as_ref().unwrap().runtime();
        Some(Console::Terminal(console_provider.terminal(runtime)?))
    } else {
        None
    };
    let monitor = config.vm.host_cpus.as_ref().map(|_| {
        storage_session
            .as_ref()
            .map_or_else(monitor_path, |session| session.runtime().join("qmp.sock"))
    });
    let mut command = Command::new(&config.vm.qemu);
    let serial = console.as_ref().and_then(Console::serial_chardev);
    command.args(config.qemu_args(
        monitor.as_deref(),
        console_log.as_deref(),
        serial.as_deref(),
    ));
    if let Some(session) = &storage_session {
        command.args(session.qemu_args(&config.vm.memory));
    }
    if let Some(console) = &console {
        command.args(console.qemu_args());
    }
    if console.is_some() {
        command.stdin(Stdio::null()).stdout(Stdio::null());
        command.stderr(fs::File::create(
            storage_session.as_ref().unwrap().runtime().join("qemu.log"),
        )?);
    }
    if let Some(cpu) = config
        .hostfs
        .as_ref()
        .and_then(|manifest| manifest.host_cpu)
    {
        // QEMU emulator/I/O threads remain off CPUs assigned to VM threads. Paused
        // VM CPU threads are repinned individually before the first instruction.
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
        if let (Some(host_cpus), Some(monitor)) = (&config.vm.host_cpus, &monitor) {
            let endpoint = Endpoint::Unix(monitor.clone());
            let mut qmp = Client::connect(&endpoint).await?;
            let threads = qmp.cpu_threads(config.vm.cpus).await?;
            for (vm_cpu, host_cpu) in host_cpus.iter().copied().enumerate() {
                platform::current().pin_thread(threads[&vm_cpu], host_cpu)?;
                if !pipe_stdio {
                    eprintln!(
                        "gflux-manager: pinned VM CPU {vm_cpu} tid={} to host cpu{host_cpu}",
                        threads[&vm_cpu]
                    );
                }
            }
            qmp.resume().await?;
        }
        Ok::<(), io::Error>(())
    }
    .await;
    if let Err(error) = setup {
        child.stop().await;
        if let Some(session) = storage_session.as_mut() {
            session.shutdown().await;
        }
        if let Some(path) = &monitor {
            let _ = fs::remove_file(path);
        }
        return Err(io::Error::new(
            error.kind(),
            format!(
                "{error}; diagnostics: {}",
                storage_session.as_ref().map_or_else(
                    || "QEMU stderr".into(),
                    |session| session.runtime().display().to_string()
                )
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
        if console.as_ref().is_some_and(Console::hung_up) && signal_deadline.is_none() {
            signal_deadline = Some(Instant::now() + Duration::from_secs(5));
        }
        if let Some(session) = &mut storage_session {
            session.check()?;
        }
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
                        && console.as_ref().is_none_or(Console::stdio_done)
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
                    console.as_mut().map_or(Ok(()), Console::resize)?;
                } else if console.is_some() {
                    if signal == Signal::HUP && console.as_ref().is_some_and(Console::hung_up) {
                        continue;
                    }
                    if signal_deadline.is_some() {
                        break Err(io::Error::new(
                            io::ErrorKind::Interrupted,
                            "repeated supervisor signal",
                        ));
                    }
                    console.as_mut().unwrap().signal(signal.as_raw())?;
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
    if let Some(session) = storage_session.as_mut() {
        session.shutdown().await;
    }
    if let Some(path) = &console_log
        && let Err(error) = &result
    {
        eprintln!("gflux-manager: {error}; console log: {}", path.display());
    }
    if let Some(path) = &monitor {
        let _ = fs::remove_file(path);
    }
    result
}

fn set_affinity(tid: i32, cpu: usize) -> io::Result<()> {
    let tid = u32::try_from(tid)
        .map_err(|_| io::Error::new(io::ErrorKind::InvalidInput, "negative thread ID"))?;
    platform::current().pin_thread(tid, cpu)
}

fn monitor_path() -> PathBuf {
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    std::env::temp_dir().join(format!("gflux-qemu-{}-{nonce}.monitor", std::process::id()))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn monitor_respects_runtime_parent() {
        assert_eq!(
            monitor_path().parent(),
            Some(std::env::temp_dir().as_path())
        );
    }

    #[test]
    fn parses_ranges_in_declared_order() {
        assert_eq!(parse_cpu_list("4-6,9,2").unwrap(), vec![4, 5, 6, 9, 2]);
    }

    #[test]
    fn rejects_duplicate_cpu() {
        assert!(parse_cpu_list("4-6,6").is_err());
    }

    #[test]
    fn rejects_descending_range() {
        assert!(parse_cpu_list("7-3").is_err());
    }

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

    #[test]
    fn rejects_memory_option_injection() {
        for memory in ["", "0", "256M,id=other", "256MM", "-1G"] {
            assert!(QemuConfig::parse(vec!["--memory".into(), memory.into()]).is_err());
        }
        assert!(QemuConfig::parse(vec!["--memory".into(), "256M".into()]).is_ok());
    }
}
