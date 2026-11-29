//! QEMU orchestration for the uos VM launch path.
use crate::exports;
use crate::oci;
use crate::platform::process;
#[cfg(test)]
use crate::qemu::parse_cpu_list;
use std::fs;
use std::io;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

// One VM CPU runs the uos sidecar; at least one more runs the guest kernel.
const MIN_APPLICATION_CPUS: usize = 2;
const DEFAULT_OCI_IMAGE: &str = "build/gflux-oci.iso";
struct QemuConfig {
    vm: crate::qemu::VmConfig,
    hostfs: Option<exports::Manifest>,
    virtiofsd: PathBuf,
}
impl QemuConfig {
    fn parse(args: Vec<String>) -> Result<Self, String> {
        let mut config = Self {
            vm: crate::qemu::VmConfig::new(crate::platform::current()),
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
        config.vm.validate(crate::platform::current())?;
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
            println!("{}", crate::platform::display_command(&argv));
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::from(2)
        }
    }
}

pub fn run(args: Vec<String>) -> ExitCode {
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
        crate::boot::boot(&config.vm, crate::platform::current())
    } else {
        run_qemu(&config, None)
    } {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::FAILURE
        }
    }
}

pub fn run_bundle(mut args: Vec<String>) -> ExitCode {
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
                return match crate::launch::linux::run_bundle(args) {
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
    let result = (|| -> io::Result<u8> {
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
        run_qemu(&config, Some(&prepared))
    })();
    match result {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-manager: {error}");
            ExitCode::FAILURE
        }
    }
}

fn run_qemu(config: &QemuConfig, bundle: Option<&oci::Prepared>) -> io::Result<u8> {
    crate::platform::vfio::preflight(&config.vm.vfio)?;
    process::install_signals()?;
    let pipe_stdio = bundle.is_some_and(|bundle| !bundle.terminal);
    if !pipe_stdio && config.vm.console_log.is_some() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "--console-log requires a non-terminal OCI bundle",
        ));
    }
    // Declare the export session before QEMU so unwinding always reaps the VM first.
    let mut storage_session = config
        .hostfs
        .as_ref()
        .map(|manifest| {
            crate::platform::current()
                .storage_provider()
                .ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::Unsupported,
                        "host storage provider unavailable",
                    )
                })?
                .start(crate::exports::StorageRequest {
                    exports: &manifest.exports,
                    host_cpu: manifest.host_cpu,
                    executable: &config.virtiofsd,
                    quiet: pipe_stdio,
                })
        })
        .transpose()?;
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
        use std::os::unix::fs::OpenOptionsExt;
        fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(path)?;
    }
    let mut bridge = if pipe_stdio {
        Some(
            crate::platform::current()
                .console_provider()
                .ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::Unsupported,
                        "host console provider unavailable",
                    )
                })?
                .stdio(storage_session.as_ref().unwrap().runtime())?,
        )
    } else {
        None
    };
    let mut terminal = if bundle.is_some_and(|bundle| bundle.terminal) {
        Some(
            crate::platform::current()
                .console_provider()
                .ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::Unsupported,
                        "host console provider unavailable",
                    )
                })?
                .terminal(storage_session.as_ref().unwrap().runtime())?,
        )
    } else {
        None
    };
    let monitor = config.vm.host_cpus.as_ref().map(|_| {
        storage_session
            .as_ref()
            .map_or_else(monitor_path, |storage_session| {
                storage_session.runtime().join("qmp.sock")
            })
    });
    let mut command = Command::new(&config.vm.qemu);
    let serial = terminal.as_ref().map(|terminal| terminal.serial_chardev());
    command.args(config.qemu_args(
        monitor.as_deref(),
        console_log.as_deref(),
        serial.as_deref(),
    ));
    if let Some(storage_session) = &storage_session {
        command.args(storage_session.qemu_args(&config.vm.memory));
    }
    if let Some(bridge) = &bridge {
        command.args(bridge.qemu_args());
    }
    if let Some(terminal) = &terminal {
        command.args(terminal.qemu_args());
    }
    if bridge.is_some() || terminal.is_some() {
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
    let mut child = process::OwnedChild::spawn(&mut command, terminal.is_some())?;
    let setup = (|| -> io::Result<()> {
        if let Some(bridge) = &mut bridge {
            bridge.connect(&mut child)?;
        }
        if let Some(terminal) = &mut terminal {
            terminal.connect(&mut child)?;
        }
        if let (Some(host_cpus), Some(monitor)) = (&config.vm.host_cpus, &monitor) {
            let endpoint = crate::qmp::Endpoint::Unix(monitor.clone());
            let mut qmp = crate::qmp::Client::connect(&endpoint)?;
            let threads = qmp.cpu_threads(config.vm.cpus)?;
            for (vm_cpu, host_cpu) in host_cpus.iter().copied().enumerate() {
                crate::platform::current().pin_thread(threads[&vm_cpu], host_cpu)?;
                if !pipe_stdio {
                    eprintln!(
                        "gflux-manager: pinned VM CPU {vm_cpu} tid={} to host cpu{host_cpu}",
                        threads[&vm_cpu]
                    );
                }
            }
            qmp.resume()?;
        }
        Ok(())
    })();

    if let Err(error) = setup {
        child.stop();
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

    let started = Instant::now();
    let mut signal_deadline = None;
    let result = (|| -> io::Result<u8> {
        loop {
            if bridge.is_some() || terminal.is_some() {
                if let Some(signal) = process::take_signal()
                    && !(signal == libc::SIGHUP
                        && terminal.as_ref().is_some_and(|terminal| terminal.hung_up()))
                {
                    if signal_deadline.is_some() {
                        return Err(io::Error::new(
                            io::ErrorKind::Interrupted,
                            "repeated supervisor signal",
                        ));
                    }
                    if let Some(bridge) = &mut bridge {
                        bridge.signal(signal)?;
                    }
                    if let Some(terminal) = &mut terminal {
                        terminal.signal(signal)?;
                    }
                    signal_deadline = Some(Instant::now() + Duration::from_secs(5));
                }
                if signal_deadline.is_some_and(|deadline| Instant::now() >= deadline) {
                    return Err(io::Error::new(
                        io::ErrorKind::Interrupted,
                        "application did not exit after forwarded signal",
                    ));
                }
            } else {
                process::interrupted()?;
            }
            if let Some(terminal) = &mut terminal {
                if process::take_resize() {
                    terminal.resize()?;
                }
                terminal.pump()?;
                if terminal.hung_up() && signal_deadline.is_none() {
                    signal_deadline = Some(Instant::now() + Duration::from_secs(5));
                }
            }
            if let Some(status) = child.try_wait()? {
                if let Some(bundle) = bundle {
                    // A monitor/host-side QEMU exit is not the application's
                    // exit status, even if QEMU happens to return zero.
                    if let Some(code) = bundle.result()?
                        && !bundle.directory.join("failed").is_file()
                        && bridge.as_ref().is_none_or(|bridge| bridge.outputs_done())
                    {
                        return Ok(code);
                    }
                    return Err(io::Error::other(format!(
                        "VM exited before a drained OCI result: {status}"
                    )));
                }
                return Ok(status.code().unwrap_or(1).clamp(0, u8::MAX as i32) as u8);
            }
            if let Some(storage_session) = &mut storage_session {
                storage_session.check()?;
            }
            if let Some(bundle) = bundle {
                if let Some(error) = bundle.failure()? {
                    return Err(io::Error::other(format!(
                        "guest init failed: {}",
                        error.trim_end()
                    )));
                }
                if let Some(status) = bundle.result()? {
                    if bridge.as_ref().is_some_and(|bridge| !bridge.outputs_done()) {
                        return Err(io::Error::other(
                            "guest result arrived before stdio drain acknowledgement",
                        ));
                    }
                    if let Some(terminal) = &terminal
                        && terminal.output_pending()?
                    {
                        continue;
                    }
                    return Ok(status);
                }
                if started.elapsed() > Duration::from_secs(30)
                    && !bundle.directory.join("started").is_file()
                {
                    return Err(io::Error::new(
                        io::ErrorKind::TimedOut,
                        "guest OCI bootstrap did not start the application",
                    ));
                }
            }
            if let Some(bridge) = &mut bridge {
                bridge.pump()?;
            } else if terminal.is_none() {
                thread::sleep(Duration::from_millis(10));
            }
        }
    })();
    // Export daemon failure is fail-stop, not a fictitious DMA reset completion.
    child.stop();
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
    crate::platform::current().pin_thread(tid, cpu)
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
