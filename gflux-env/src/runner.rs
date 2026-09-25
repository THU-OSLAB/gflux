use crate::{hostfs, oci, supervisor};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::{self, Read, Write};
use std::os::unix::net::UnixStream;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, ExitCode, Stdio};
use std::thread;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

const DEFAULT_IMAGE: &str = "build/gflux-r0.iso";
const DEFAULT_MEMORY: &str = "256M";
const DEFAULT_GUEST_NAME: &str = "gflux";
const DEFAULT_CPUS: usize = 1;
// One native vCPU serves R0's sidecar; at least one more runs Linux.
const MIN_APPLICATION_CPUS: usize = 2;
const DEFAULT_OCI_IMAGE: &str = "build/gflux-oci.iso";
const THREAD_DISCOVERY_TIMEOUT: Duration = Duration::from_secs(5);
const THREAD_DISCOVERY_INTERVAL: Duration = Duration::from_millis(10);
const LINUX_CPU_SET_BITS: usize = 1024;
const BITS_PER_WORD: usize = u64::BITS as usize;
const CPU_SET_WORDS: usize = LINUX_CPU_SET_BITS / BITS_PER_WORD;

unsafe extern "C" {
    fn sched_setaffinity(pid: i32, cpusetsize: usize, mask: *const CpuSet) -> i32;
}

#[repr(C)]
struct CpuSet {
    words: [u64; CPU_SET_WORDS],
}

impl CpuSet {
    fn one(cpu: usize) -> io::Result<Self> {
        if cpu >= LINUX_CPU_SET_BITS {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                format!("host CPU {cpu} exceeds Linux cpu_set_t capacity"),
            ));
        }
        let mut set = Self {
            words: [0; CPU_SET_WORDS],
        };
        set.words[cpu / BITS_PER_WORD] = 1_u64 << (cpu % BITS_PER_WORD);
        Ok(set)
    }
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum Accelerator {
    Kvm,
    Tcg,
}

impl Accelerator {
    fn parse(value: &str) -> Result<Self, String> {
        match value {
            "kvm" => Ok(Self::Kvm),
            "tcg" => Ok(Self::Tcg),
            _ => Err(format!(
                "unsupported accelerator {value:?}; expected kvm or tcg"
            )),
        }
    }

    fn name(self) -> &'static str {
        match self {
            Self::Kvm => "kvm",
            Self::Tcg => "tcg",
        }
    }

    fn cpu_model(self) -> &'static str {
        match self {
            Self::Kvm => "host",
            Self::Tcg => "max",
        }
    }
}

struct QemuConfig {
    name: String,
    image: PathBuf,
    cpus: usize,
    memory: String,
    accelerator: Accelerator,
    host_cpus: Option<Vec<usize>>,
    hostfs: Option<hostfs::Manifest>,
    virtiofsd: PathBuf,
    console_log: Option<PathBuf>,
}

impl QemuConfig {
    fn parse(args: Vec<String>) -> Result<Self, String> {
        let mut config = Self {
            name: DEFAULT_GUEST_NAME.to_owned(),
            image: PathBuf::from(DEFAULT_IMAGE),
            cpus: DEFAULT_CPUS,
            memory: DEFAULT_MEMORY.to_owned(),
            accelerator: Accelerator::Kvm,
            host_cpus: None,
            hostfs: None,
            virtiofsd: PathBuf::from("virtiofsd"),
            console_log: None,
        };

        let mut iter = args.into_iter();
        while let Some(option) = iter.next() {
            let value = iter
                .next()
                .ok_or_else(|| format!("missing value for {option}"))?;
            match option.as_str() {
                "--name" => config.name = value,
                "--image" => config.image = PathBuf::from(value),
                "--cpus" => {
                    config.cpus = value
                        .parse()
                        .map_err(|_| format!("invalid vCPU count {value:?}"))?;
                }
                "--memory" => config.memory = value,
                "--accel" => config.accelerator = Accelerator::parse(&value)?,
                "--host-cpus" => config.host_cpus = Some(parse_cpu_list(&value)?),
                "--hostfs" => {
                    config.hostfs = Some(
                        hostfs::Manifest::load(Path::new(&value))
                            .map_err(|error| error.to_string())?,
                    )
                }
                "--virtiofsd" => config.virtiofsd = PathBuf::from(value),
                "--console-log" => {
                    if value.contains([',', '\0']) {
                        return Err("invalid console-log path".into());
                    }
                    config.console_log = Some(PathBuf::from(value));
                }
                _ => return Err(format!("unknown option {option:?}")),
            }
        }

        if config.cpus == 0 {
            return Err("vCPU count must be non-zero".to_owned());
        }
        let memory_digits = config.memory.trim_end_matches(['K', 'M', 'G', 'T']);
        if memory_digits.is_empty()
            || !memory_digits.bytes().all(|b| b.is_ascii_digit())
            || config.memory.len() - memory_digits.len() > 1
            || !matches!(memory_digits.parse::<u64>(), Ok(1..))
        {
            return Err("memory must be a positive integer with optional K/M/G/T suffix".into());
        }
        if config.name.is_empty()
            || !config
                .name
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric() || byte == b'-' || byte == b'_')
        {
            return Err(
                "guest name may contain only ASCII letters, digits, '-' and '_'".to_owned(),
            );
        }
        if let Some(host_cpus) = &config.host_cpus
            && host_cpus.len() != config.cpus
        {
            return Err(format!(
                "--host-cpus contains {} CPUs but --cpus requests {}",
                host_cpus.len(),
                config.cpus
            ));
        }
        if let Some(manifest) = &config.hostfs {
            manifest
                .check_cpus(config.host_cpus.as_deref())
                .map_err(|error| error.to_string())?;
        }
        Ok(config)
    }

    fn qemu_args(
        &self,
        monitor: Option<&Path>,
        runtime: Option<&Path>,
        console_log: Option<&Path>,
        console_socket: Option<&Path>,
    ) -> Vec<String> {
        let mut args = vec![
            "-name".to_owned(),
            format!("{},debug-threads=on", self.name),
            "-machine".to_owned(),
            format!("q35,accel={}", self.accelerator.name()),
            "-cpu".to_owned(),
            self.accelerator.cpu_model().to_owned(),
            "-smp".to_owned(),
            self.cpus.to_string(),
            "-m".to_owned(),
            self.memory.clone(),
            "-display".to_owned(),
            "none".to_owned(),
            "-serial".to_owned(),
            "chardev:gflux-stdio".to_owned(),
            "-chardev".to_owned(),
            console_socket.map_or_else(
                || {
                    console_log.map_or_else(
                        || "stdio,id=gflux-stdio,signal=off".to_owned(),
                        |path| format!("file,id=gflux-stdio,path={},append=on", path.display()),
                    )
                },
                |path| format!("socket,id=gflux-stdio,path={}", path.display()),
            ),
            "-monitor".to_owned(),
            "none".to_owned(),
            "-no-reboot".to_owned(),
            "-no-shutdown".to_owned(),
            "-cdrom".to_owned(),
            self.image.display().to_string(),
        ];
        if let Some(path) = monitor {
            // Pause before the first guest instruction. vCPU threads exist at
            // this point, so every one can be pinned before measurements begin.
            args.push("-S".to_owned());
            args.push("-qmp".to_owned());
            args.push(format!("unix:{},server=on,wait=off", path.display()));
        }
        if let (Some(manifest), Some(runtime)) = (&self.hostfs, runtime) {
            args.extend(manifest.qemu_args(runtime, &self.memory));
        }
        args
    }
}

pub fn print_command(args: Vec<String>) -> ExitCode {
    match QemuConfig::parse(args) {
        Ok(config) => {
            if config.console_log.is_some() {
                eprintln!("gflux-env: --console-log requires run-bundle with terminal=false");
                return ExitCode::from(2);
            }
            if config.hostfs.is_some() {
                eprintln!(
                    "gflux-env: hostfs requires run-r0 to supervise backends; no standalone QEMU command"
                );
                return ExitCode::from(2);
            }
            let mut argv = vec!["qemu-system-x86_64".to_owned()];
            argv.extend(config.qemu_args(None, None, None, None));
            println!("{}", shell_join(&argv));
            ExitCode::SUCCESS
        }
        Err(error) => {
            eprintln!("gflux-env: {error}");
            ExitCode::from(2)
        }
    }
}

pub fn run(args: Vec<String>) -> ExitCode {
    let config = match QemuConfig::parse(args) {
        Ok(config) => config,
        Err(error) => {
            eprintln!("gflux-env: {error}");
            return ExitCode::from(2);
        }
    };
    if !config.image.is_file() {
        eprintln!("gflux-env: image not found: {}", config.image.display());
        return ExitCode::FAILURE;
    }

    match run_qemu(&config, None) {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-env: {error}");
            ExitCode::FAILURE
        }
    }
}

pub fn run_bundle(args: Vec<String>) -> ExitCode {
    let result = (|| -> io::Result<u8> {
        let mut common = Vec::new();
        let mut bundle = None;
        let mut backend_cpu = None;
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
                "--backend-cpu" => {
                    backend_cpu = Some(value.parse::<usize>().map_err(|_| {
                        io::Error::new(io::ErrorKind::InvalidInput, "invalid backend CPU")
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
        if config.cpus < MIN_APPLICATION_CPUS {
            return Err(io::Error::new(
                io::ErrorKind::InvalidInput,
                "native application boot requires a sidecar vCPU and at least one Linux vCPU",
            ));
        }
        if !config.image.is_file() {
            return Err(io::Error::new(
                io::ErrorKind::NotFound,
                "OCI bootstrap image not found",
            ));
        }
        let prepared = oci::prepare(&bundle, backend_cpu)?;
        prepared.manifest.check_cpus(config.host_cpus.as_deref())?;
        config.hostfs = Some(prepared.manifest.clone());
        if prepared.terminal {
            eprintln!("gflux-env: OCI control {}", prepared.directory.display());
        }
        run_qemu(&config, Some(&prepared))
    })();
    match result {
        Ok(code) => ExitCode::from(code),
        Err(error) => {
            eprintln!("gflux-env: {error}");
            ExitCode::FAILURE
        }
    }
}

fn run_qemu(config: &QemuConfig, bundle: Option<&oci::Prepared>) -> io::Result<u8> {
    supervisor::install_signals()?;
    let pipe_stdio = bundle.is_some_and(|bundle| !bundle.terminal);
    if !pipe_stdio && config.console_log.is_some() {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "--console-log requires a non-terminal OCI bundle",
        ));
    }
    // Declare backends before QEMU so unwinding always reaps the VM first.
    let mut backends = config
        .hostfs
        .as_ref()
        .map(|manifest| hostfs::Backends::start(manifest, &config.virtiofsd, pipe_stdio))
        .transpose()?;
    let console_log = pipe_stdio.then(|| {
        config
            .console_log
            .clone()
            .unwrap_or_else(|| backends.as_ref().unwrap().runtime.join("console.log"))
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
        Some(crate::stdio_bridge::Bridge::new(
            &backends.as_ref().unwrap().runtime,
        )?)
    } else {
        None
    };
    let mut terminal = if bundle.is_some_and(|bundle| bundle.terminal) {
        Some(crate::terminal_bridge::Bridge::new(
            &backends.as_ref().unwrap().runtime,
        )?)
    } else {
        None
    };
    let monitor = config.host_cpus.as_ref().map(|_| {
        backends
            .as_ref()
            .map_or_else(monitor_path, |backends| backends.runtime.join("qmp.sock"))
    });
    let mut command = Command::new("qemu-system-x86_64");
    command.args(config.qemu_args(
        monitor.as_deref(),
        backends.as_ref().map(|b| b.runtime.as_path()),
        console_log.as_deref(),
        terminal.as_ref().map(|terminal| terminal.serial_path()),
    ));
    if let Some(bridge) = &bridge {
        command.args(bridge.qemu_args());
    }
    if let Some(terminal) = &terminal {
        command.args(terminal.qemu_args());
    }
    if bridge.is_some() || terminal.is_some() {
        command.stdin(Stdio::null()).stdout(Stdio::null());
        command.stderr(fs::File::create(
            backends.as_ref().unwrap().runtime.join("qemu.log"),
        )?);
    }
    if let Some(cpu) = config
        .hostfs
        .as_ref()
        .and_then(|manifest| manifest.backend_cpu)
    {
        // QEMU emulator/I/O threads remain off measured vCPU CPUs. Paused
        // vCPU threads are repinned individually before the first instruction.
        unsafe {
            command.pre_exec(move || set_affinity(0, cpu));
        }
    }

    // OCI terminal ownership stays in the supervisor. A host PTY hangup
    // must reach guest Linux before QEMU is stopped and its result is lost.
    let mut child = supervisor::OwnedChild::spawn(&mut command, terminal.is_some())?;
    let setup = (|| -> io::Result<()> {
        if let Some(bridge) = &mut bridge {
            bridge.connect(&mut child)?;
        }
        if let Some(terminal) = &mut terminal {
            terminal.connect(&mut child)?;
        }
        if let (Some(host_cpus), Some(monitor)) = (&config.host_cpus, &monitor) {
            let threads = wait_for_vcpu_threads(child.id(), config.cpus, &mut child)?;
            for (vcpu, host_cpu) in host_cpus.iter().copied().enumerate() {
                let tid = threads.get(&vcpu).copied().ok_or_else(|| {
                    io::Error::new(
                        io::ErrorKind::NotFound,
                        format!("QEMU did not create vCPU thread {vcpu}"),
                    )
                })?;
                set_affinity(tid, host_cpu)?;
                if !pipe_stdio {
                    eprintln!("gflux-env: pinned vcpu{vcpu} tid={tid} to host cpu{host_cpu}");
                }
            }
            resume_qemu(monitor)?;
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
                backends.as_ref().map_or_else(
                    || "QEMU stderr".into(),
                    |backend| backend.runtime.display().to_string()
                )
            ),
        ));
    }

    let started = Instant::now();
    let mut signal_deadline = None;
    let result = (|| -> io::Result<u8> {
        loop {
            if bridge.is_some() || terminal.is_some() {
                if let Some(signal) = supervisor::take_signal()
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
                supervisor::interrupted()?;
            }
            if let Some(terminal) = &mut terminal {
                if supervisor::take_resize() {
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
            if let Some(backends) = &mut backends {
                backends.check()?;
            }
            if let Some(bundle) = bundle {
                if bundle.directory.join("failed").is_file() {
                    return Err(io::Error::other(
                        "guest OCI bootstrap failed (see console log)",
                    ));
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
    // Backend failure is fail-stop, not a fictitious DMA reset completion.
    child.stop();
    if let Some(path) = &console_log
        && let Err(error) = &result
    {
        eprintln!("gflux-env: {error}; console log: {}", path.display());
    }
    if let Some(path) = &monitor {
        let _ = fs::remove_file(path);
    }
    result
}

fn wait_for_vcpu_threads(
    pid: u32,
    expected: usize,
    child: &mut supervisor::OwnedChild,
) -> io::Result<BTreeMap<usize, i32>> {
    let deadline = Instant::now() + THREAD_DISCOVERY_TIMEOUT;
    loop {
        supervisor::interrupted()?;
        let threads = discover_vcpu_threads(pid)?;
        if threads.len() == expected {
            return Ok(threads);
        }
        if let Some(status) = child.try_wait()? {
            return Err(io::Error::other(format!(
                "QEMU exited during vCPU discovery with {status}"
            )));
        }
        if Instant::now() >= deadline {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                format!(
                    "found {} of {expected} QEMU vCPU threads for pid {pid}",
                    threads.len()
                ),
            ));
        }
        thread::sleep(THREAD_DISCOVERY_INTERVAL);
    }
}

fn discover_vcpu_threads(pid: u32) -> io::Result<BTreeMap<usize, i32>> {
    let mut threads = BTreeMap::new();
    for entry in fs::read_dir(format!("/proc/{pid}/task"))? {
        let entry = entry?;
        let tid: i32 = match entry.file_name().to_string_lossy().parse() {
            Ok(tid) => tid,
            Err(_) => continue,
        };
        let name = fs::read_to_string(entry.path().join("comm"))?;
        let Some(rest) = name.trim().strip_prefix("CPU ") else {
            continue;
        };
        let digits: String = rest.chars().take_while(char::is_ascii_digit).collect();
        if let Ok(vcpu) = digits.parse() {
            threads.insert(vcpu, tid);
        }
    }
    Ok(threads)
}

fn set_affinity(tid: i32, cpu: usize) -> io::Result<()> {
    let set = CpuSet::one(cpu)?;
    let result = unsafe { sched_setaffinity(tid, size_of::<CpuSet>(), &set) };
    if result == 0 {
        Ok(())
    } else {
        Err(io::Error::last_os_error())
    }
}

fn resume_qemu(path: &Path) -> io::Result<()> {
    let deadline = Instant::now() + THREAD_DISCOVERY_TIMEOUT;
    loop {
        match UnixStream::connect(path) {
            Ok(mut monitor) => {
                monitor.set_read_timeout(Some(Duration::from_secs(1)))?;
                // QMP provides acknowledged state transitions. Do not rely on
                // a best-effort HMP write that can be lost when the socket closes.
                let greeting = read_qmp_line(&mut monitor)?;
                if !greeting.contains("\"QMP\"") {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "QEMU monitor did not send a QMP greeting",
                    ));
                }
                qmp_execute(&mut monitor, "qmp_capabilities")?;
                qmp_execute(&mut monitor, "cont")?;
                return Ok(());
            }
            Err(_) if Instant::now() < deadline => {
                thread::sleep(THREAD_DISCOVERY_INTERVAL);
            }
            Err(error) => return Err(error),
        }
    }
}

fn qmp_execute(stream: &mut UnixStream, command: &str) -> io::Result<()> {
    writeln!(stream, "{{\"execute\":\"{command}\"}}")?;
    stream.flush()?;
    loop {
        let response = read_qmp_line(stream)?;
        if response.contains("\"return\"") {
            return Ok(());
        }
        if response.contains("\"error\"") {
            return Err(io::Error::other(format!(
                "QMP command {command:?} failed: {response}"
            )));
        }
        // Ignore asynchronous QMP events and wait for this command's reply.
    }
}

fn read_qmp_line(stream: &mut UnixStream) -> io::Result<String> {
    const MAX_QMP_LINE: usize = 64 * 1024;
    let mut bytes = Vec::new();
    let mut byte = [0_u8; 1];
    while bytes.len() < MAX_QMP_LINE {
        stream.read_exact(&mut byte)?;
        if byte[0] == b'\n' {
            return String::from_utf8(bytes)
                .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error));
        }
        if byte[0] != b'\r' {
            bytes.push(byte[0]);
        }
    }
    Err(io::Error::new(
        io::ErrorKind::InvalidData,
        "QMP response exceeds line-size limit",
    ))
}

fn parse_cpu_list(value: &str) -> Result<Vec<usize>, String> {
    let mut cpus = Vec::new();
    let mut seen = BTreeSet::new();
    for part in value.split(',') {
        if let Some((start, end)) = part.split_once('-') {
            let start: usize = start
                .parse()
                .map_err(|_| format!("invalid CPU range {part:?}"))?;
            let end: usize = end
                .parse()
                .map_err(|_| format!("invalid CPU range {part:?}"))?;
            if start > end {
                return Err(format!("descending CPU range {part:?}"));
            }
            for cpu in start..=end {
                push_cpu(&mut cpus, &mut seen, cpu)?;
            }
        } else {
            let cpu = part
                .parse()
                .map_err(|_| format!("invalid CPU number {part:?}"))?;
            push_cpu(&mut cpus, &mut seen, cpu)?;
        }
    }
    if cpus.is_empty() {
        return Err("host CPU list must not be empty".to_owned());
    }
    Ok(cpus)
}

fn push_cpu(cpus: &mut Vec<usize>, seen: &mut BTreeSet<usize>, cpu: usize) -> Result<(), String> {
    if !seen.insert(cpu) {
        return Err(format!("host CPU {cpu} appears more than once"));
    }
    cpus.push(cpu);
    Ok(())
}

fn monitor_path() -> PathBuf {
    let nonce = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default()
        .as_nanos();
    std::env::temp_dir().join(format!("gflux-qemu-{}-{nonce}.monitor", std::process::id()))
}

fn shell_join(args: &[String]) -> String {
    args.iter()
        .map(|arg| {
            if arg
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric() || b"-_./,=".contains(&byte))
            {
                arg.clone()
            } else {
                format!("'{}'", arg.replace('\'', "'\\''"))
            }
        })
        .collect::<Vec<_>>()
        .join(" ")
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
    fn host_cpu_count_must_match_vcpu_count() {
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
