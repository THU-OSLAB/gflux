//! Linux process lifecycle consumes the same prepared OCI resources as the
//! monitor controller. Backend internals are reached only through their CLI.
use crate::{
    oci,
    platform::process::{self as supervisor, OwnedChild},
};
use gflux_abi::{
    bootstrap::{HostMount, LinuxBoot},
    launch,
    native::Description,
};
use gflux_manager_host::file_export::FileExport;
use std::fs;
use std::io::{self, Write};
use std::os::unix::fs::OpenOptionsExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{Duration, Instant};

struct Options {
    bundle: PathBuf,
    executable: PathBuf,
    kernel: PathBuf,
    init: PathBuf,
    runtime: PathBuf,
    cpus: Vec<u32>,
    timer_cpu: Option<u32>,
    memory: u64,
    counter_hz: u64,
    console_log: Option<PathBuf>,
    console_socket: Option<PathBuf>,
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
fn path(path: &Path) -> io::Result<String> {
    fs::canonicalize(path)?
        .into_os_string()
        .into_string()
        .map_err(|_| invalid("native resource path is not UTF-8"))
}

impl Options {
    fn parse(args: Vec<String>) -> io::Result<Self> {
        let mut options = std::collections::BTreeMap::new();
        let mut args = args.into_iter();
        while let Some(option) = args.next() {
            if ![
                "--bundle",
                "--linux-backend",
                "--kernel",
                "--init",
                "--runtime",
                "--host-cpus",
                "--timer-cpu",
                "--memory",
                "--counter-hz",
                "--console-log",
                "--console-socket",
            ]
            .contains(&option.as_str())
            {
                return Err(invalid(&format!("unknown Linux option {option}")));
            }
            let value = args
                .next()
                .ok_or_else(|| invalid("missing Linux option value"))?;
            if options.insert(option, value).is_some() {
                return Err(invalid("duplicate Linux option"));
            }
        }
        let required = |name| {
            options
                .get(name)
                .cloned()
                .ok_or_else(|| invalid(&format!("{name} is required for Linux")))
        };
        let cpus = crate::qemu::parse_cpu_list(&required("--host-cpus")?)
            .map_err(|error| invalid(&error))?
            .into_iter()
            .map(|cpu| cpu as u32)
            .collect();
        let number = |name, default| {
            options.get(name).map_or(Ok(default), |value| {
                value
                    .parse::<u64>()
                    .map_err(|_| invalid("invalid numeric Linux option"))
            })
        };
        let kernel = PathBuf::from(required("--kernel")?);
        let executable = options
            .get("--linux-backend")
            .map(PathBuf::from)
            .unwrap_or_else(|| kernel.with_file_name("gflux-backend-linux"));
        Ok(Self {
            bundle: required("--bundle")?.into(),
            executable,
            kernel,
            init: required("--init")?.into(),
            runtime: required("--runtime")?.into(),
            cpus,
            timer_cpu: options
                .get("--timer-cpu")
                .map(|value| value.parse().map_err(|_| invalid("invalid timer CPU")))
                .transpose()?,
            memory: number("--memory", 512 << 20)?,
            counter_hz: number("--counter-hz", 0)?,
            console_log: options.get("--console-log").map(PathBuf::from),
            console_socket: options.get("--console-socket").map(PathBuf::from),
        })
    }
}

fn boot(
    options: &Options,
    prepared: &oci::Prepared,
    description: &Description,
) -> io::Result<(LinuxBoot, Vec<FileExport>)> {
    if options.cpus.is_empty() || options.cpus.len() > description.max_cpus as usize {
        return Err(invalid("invalid Linux CPU placement"));
    }
    let launch = launch::Launch::decode(&fs::read(prepared.directory.join("launch.bin"))?)
        .map_err(|error| invalid(&error.to_string()))?;
    if launch.flags & launch::IMMUTABLE_EXEC != 0 {
        return Err(invalid(
            "immutable execution images require the monitor ABI",
        ));
    }
    let mut mounts = Vec::new();
    let mut file_exports = Vec::new();
    for export in &prepared.manifest.exports {
        if export.cache == crate::storage::Cache::Mutable {
            return Err(invalid(
                "native hostfs needs exclusive or immutable export caching",
            ));
        }
        let source = if launch
            .mounts
            .iter()
            .any(|m| m.source == export.tag && m.kind == launch::FILE_EXPORT)
        {
            let stage = prepared.directory.join(format!("file-{}", export.tag));
            file_exports.push(FileExport::prepare(&export.source, &stage)?);
            path(&stage)?
        } else {
            path(&export.source)?
        };
        mounts.push(HostMount {
            source,
            target: if export.tag == "gflux-control" {
                "/gflux-control".into()
            } else {
                format!("/gflux-exports/{}", export.tag)
            },
            readonly: export.read_only,
        });
    }
    let init = fs::canonicalize(&options.init)?;
    if !init.is_file() {
        return Err(invalid("--init must name the built gflux-init executable"));
    }
    mounts.push(HostMount {
        source: path(init.parent().unwrap())?,
        target: "/gflux-bootstrap".into(),
        readonly: true,
    });
    mounts.push(HostMount {
        source: path(&options.runtime)?,
        target: "/gflux-runtime".into(),
        readonly: true,
    });
    let program = format!(
        "/gflux-bootstrap/{}",
        init.file_name()
            .unwrap()
            .to_str()
            .ok_or_else(|| invalid("init filename"))?
    );
    Ok((
        LinuxBoot {
            version: 1,
            kernel: path(&options.kernel)?,
            // Init installs the selected libc at the workload's ordinary ELF
            // paths. A bootstrap-only interpreter override would outlive chroot.
            interpreter: String::new(),
            arguments: vec![
                program.clone(),
                "--transport".into(),
                "linux".into(),
                "--rights".into(),
                description.application_rights.to_string(),
            ],
            program,
            environment: vec!["PATH=/bin:/usr/bin".into()],
            cpus: options.cpus.clone(),
            timer_cpu: options.timer_cpu,
            memory_bytes: options.memory,
            oom_score_adj: launch.oom_score_adj,
            dma_bytes: 0,
            counter_hz: options.counter_hz,
            command_line: "console=flux_cons0".into(),
            diagnostics: Some(
                options
                    .console_log
                    .as_deref()
                    .unwrap_or(&prepared.directory.join("console.log"))
                    .display()
                    .to_string(),
            ),
            mounts,
        },
        file_exports,
    ))
}

struct Terminal(Option<libc::termios>);
impl Terminal {
    fn acquire(enabled: bool) -> io::Result<Self> {
        if !enabled {
            return Ok(Self(None));
        }
        let mut saved = unsafe { std::mem::zeroed() };
        if unsafe { libc::tcgetattr(0, &mut saved) } != 0 {
            return Err(io::Error::last_os_error());
        }
        let mut raw = saved;
        unsafe {
            libc::cfmakeraw(&mut raw);
        }
        if unsafe { libc::tcsetattr(0, libc::TCSANOW, &raw) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Self(Some(saved)))
    }
}
impl Drop for Terminal {
    fn drop(&mut self) {
        if let Some(saved) = &self.0 {
            unsafe {
                libc::tcsetattr(0, libc::TCSANOW, saved);
            }
        }
    }
}

pub fn run_bundle(args: Vec<String>) -> io::Result<u8> {
    supervise(args, None)
}

/// Run the Linux backend under a supervisor that waits for OCI start.
pub fn supervise(args: Vec<String>, control: Option<&Path>) -> io::Result<u8> {
    let options = Options::parse(args)?;
    let executable = fs::canonicalize(&options.executable)?;
    let output = Command::new(&executable)
        .args(["describe", "--kernel"])
        .arg(&options.kernel)
        .output()?;
    if !output.status.success() {
        return Err(io::Error::other(format!(
            "Linux backend ABI probe failed: {}",
            String::from_utf8_lossy(&output.stderr)
        )));
    }
    let description: Description =
        serde_json::from_slice(&output.stdout).map_err(io::Error::other)?;
    let prepared = match control {
        Some(directory) => oci::prepare_linux_created(&options.bundle, directory)?,
        None => oci::prepare_linux(&options.bundle)?,
    };
    let (config, file_exports) = boot(&options, &prepared, &description)?;
    let config_path = prepared.directory.join("boot.json");
    let mut file = fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o400)
        .open(&config_path)?;
    file.write_all(&serde_json::to_vec(&config)?)?;
    file.sync_all()?;
    drop(file);
    supervisor::install_signals()?;
    let _terminal = Terminal::acquire(prepared.terminal && options.console_socket.is_none())?;
    let mut command = Command::new(executable);
    command.arg("run").arg("--config").arg(&config_path);
    if let Some(socket) = &options.console_socket {
        if !prepared.terminal {
            return Err(invalid("--console-socket requires process.terminal"));
        }
        let (width, height) = prepared.console_size;
        gflux_manager_host::oci_console::attach(&mut command, socket, width, height)?;
    }
    FileExport::install(&mut command, file_exports);
    let cgroup_lock = match (
        prepared.cgroup_path.as_ref(),
        control.and_then(Path::parent),
    ) {
        (Some(_), Some(state)) => Some(gflux_manager_host::cgroup::lock_state_root(state)?),
        _ => None,
    };
    let mut placement = prepared
        .cgroup_path
        .as_deref()
        .map(gflux_manager_host::cgroup::Placement::prepare)
        .transpose()?;
    if let Some(group) = &mut placement {
        if let Some(control) = control {
            group.enter_supervisor(
                control
                    .parent()
                    .ok_or_else(|| invalid("missing container directory"))?,
            )?;
        } else {
            group.place_child(&mut command)?;
        }
    }
    drop(cgroup_lock);
    let mut child = if control.is_some() {
        OwnedChild::spawn_container(&mut command)?
    } else {
        OwnedChild::spawn(&mut command, true)?
    };
    drop(command);
    if let Some(control) = control {
        let backend = supervisor::ProcessIdentity::capture(child.id() as i32)?;
        let path = control
            .parent()
            .ok_or_else(|| invalid("missing container directory"))?
            .join("backend.json");
        let fd = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(path)?;
        serde_json::to_writer(fd, &backend)?;
    }
    let mut bootstrap = Instant::now();
    let mut signal_deadline = None;
    loop {
        if let Some(signal) = supervisor::take_signal() {
            if signal_deadline.is_some() {
                return Err(io::Error::new(
                    io::ErrorKind::Interrupted,
                    "repeated supervisor signal",
                ));
            }
            unsafe {
                let value = libc::sigval {
                    sival_ptr: gflux_abi::linux::kill_signal(signal) as usize as *mut libc::c_void,
                };
                if libc::sigqueue(child.id() as _, gflux_abi::linux::SIGNAL_DOORBELL, value) != 0 {
                    return Err(io::Error::last_os_error());
                }
            }
            signal_deadline = Some(Instant::now() + Duration::from_secs(5));
        }
        if signal_deadline.is_some_and(|deadline| Instant::now() >= deadline) {
            return Err(io::Error::new(
                io::ErrorKind::Interrupted,
                "Linux workload did not exit after signal",
            ));
        }
        if let Some(status) = child.try_wait()? {
            return match prepared.result()? {
                Some(code)
                    if status.code() == Some(code as i32)
                        && !prepared.directory.join("failed").exists() =>
                {
                    Ok(code)
                }
                _ => Err(io::Error::other(format!(
                    "Linux backend exited without a matching workload result ({status}); control: {}",
                    prepared.directory.display()
                ))),
            };
        }
        if control.is_some()
            && prepared.directory.join("created").exists()
            && !prepared.directory.join("start").exists()
        {
            bootstrap = Instant::now();
        }
        if !prepared.directory.join("started").exists()
            && bootstrap.elapsed() > Duration::from_secs(30)
        {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "Linux bootstrap timeout",
            ));
        }
        if let Some(error) = prepared.failure()? {
            return Err(io::Error::other(format!(
                "LibOS init failed: {}",
                error.trim_end()
            )));
        }
        std::thread::sleep(Duration::from_millis(10));
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;
    use std::sync::atomic::{AtomicUsize, Ordering};
    static SERIAL: std::sync::Mutex<()> = std::sync::Mutex::new(());
    static NEXT: AtomicUsize = AtomicUsize::new(0);

    struct Fixture(PathBuf);
    impl Fixture {
        fn new() -> Self {
            let root = std::env::temp_dir().join(format!(
                "gflux-native-test-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::create_dir(&root).unwrap();
            for name in ["rootfs", "runtime"] {
                fs::create_dir(root.join(name)).unwrap();
            }
            fs::write(root.join("init"), b"fixture").unwrap();
            fs::write(root.join("kernel"), b"fixture").unwrap();
            fs::write(root.join("config.json"),r#"{"ociVersion":"1.2.0","root":{"path":"rootfs"},"process":{"args":["/bin/true"],"env":["PATH=/bin"],"cwd":"/","terminal":false,"user":{"uid":0,"gid":0}},"linux":{"namespaces":[{"type":"mount"}]}}"#).unwrap();
            Self(root)
        }
    }
    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    #[test]
    fn lifecycle_stop_uses_the_dedicated_queued_control_signal() {
        let _guard = SERIAL.lock().unwrap();
        let fixture = Fixture::new();
        let root = &fixture.0;
        let executable = root.join("backend");
        let description = Description {
            magic: gflux_abi::native::MAGIC,
            version: 1,
            arch: gflux_abi::native::X86,
            max_cpus: 4,
            ..Description::default()
        };
        let json = serde_json::to_string(&description).unwrap();
        let record = root.join("control-path");
        let script = format!(
            r#"#!/usr/bin/python3
import json,sys,pathlib,signal
if sys.argv[1]=='describe':
    print({json:?})
else:
    signal.pthread_sigmask(signal.SIG_BLOCK,{{64}})
    boot=json.loads(pathlib.Path(sys.argv[3]).read_text())
    control=pathlib.Path(next(m['source'] for m in boot['mounts'] if m['target']=='/gflux-control'))
    (control/'started').write_text('started\n')
    pathlib.Path({record:?}).write_text(str(control))
    info=signal.sigwaitinfo({{64}})
    assert info.si_signo==64 and info.si_code==-1 and info.si_status==0xf01, info
    (control/'result').write_text('exit 143\n')
    sys.exit(143)
"#,
            record = record.to_str().unwrap()
        );
        fs::write(&executable, script).unwrap();
        fs::set_permissions(&executable, fs::Permissions::from_mode(0o700)).unwrap();
        let watched = record.clone();
        let sender = std::thread::spawn(move || {
            let deadline = Instant::now() + Duration::from_secs(5);
            while !watched.exists() {
                assert!(Instant::now() < deadline, "backend never became ready");
                std::thread::sleep(Duration::from_millis(5));
            }
            unsafe {
                libc::raise(libc::SIGTERM);
            }
        });
        let args = vec![
            "--bundle".into(),
            root.display().to_string(),
            "--linux-backend".into(),
            executable.display().to_string(),
            "--kernel".into(),
            root.join("kernel").display().to_string(),
            "--init".into(),
            root.join("init").display().to_string(),
            "--runtime".into(),
            root.join("runtime").display().to_string(),
            "--host-cpus".into(),
            "1,2".into(),
            "--timer-cpu".into(),
            "0".into(),
        ];
        let result = run_bundle(args);
        sender.join().unwrap();
        assert_eq!(result.unwrap(), 143);
        fs::remove_dir_all(fs::read_to_string(record).unwrap()).unwrap();
    }

    #[test]
    fn process_contract_requires_both_workload_result_and_backend_status() {
        let _guard = SERIAL.lock().unwrap();
        let fixture = Fixture::new();
        let root = &fixture.0;
        let executable = root.join("backend");
        let description = Description {
            magic: gflux_abi::native::MAGIC,
            version: 1,
            arch: gflux_abi::native::X86,
            max_cpus: 4,
            ..Description::default()
        };
        let json = serde_json::to_string(&description).unwrap();
        let control_record = root.join("control-path");
        let script = format!(
            r#"#!/usr/bin/python3
import json,sys,pathlib
if sys.argv[1]=='describe':
    print({json:?})
else:
    boot=json.loads(pathlib.Path(sys.argv[3]).read_text())
    assert boot['arguments'][1:3]==['--transport','linux']
    control=pathlib.Path(next(m['source'] for m in boot['mounts'] if m['target']=='/gflux-control'))
    assert (control/'launch.bin').read_bytes().startswith(b'GFLXOCI6')
    pathlib.Path({record:?}).write_text(str(control))
    (control/'started').write_text('started\n')
    (control/'result').write_text('exit 7\n')
    sys.exit(7)
"#,
            record = control_record.to_str().unwrap()
        );
        fs::write(&executable, script).unwrap();
        fs::set_permissions(&executable, fs::Permissions::from_mode(0o700)).unwrap();
        let args = vec![
            "--bundle".into(),
            root.display().to_string(),
            "--linux-backend".into(),
            executable.display().to_string(),
            "--kernel".into(),
            root.join("kernel").display().to_string(),
            "--init".into(),
            root.join("init").display().to_string(),
            "--runtime".into(),
            root.join("runtime").display().to_string(),
            "--host-cpus".into(),
            "1,2".into(),
            "--timer-cpu".into(),
            "0".into(),
        ];
        assert_eq!(run_bundle(args.clone()).unwrap(), 7);
        let control = fs::read_to_string(&control_record).unwrap();
        fs::remove_dir_all(control).unwrap();
        let script = fs::read_to_string(&executable)
            .unwrap()
            .replace("sys.exit(7)", "sys.exit(0)");
        fs::write(&executable, script).unwrap();
        assert!(
            run_bundle(args)
                .unwrap_err()
                .to_string()
                .contains("matching workload result")
        );
        let control = fs::read_to_string(&control_record).unwrap();
        fs::remove_dir_all(control).unwrap();
    }
}
