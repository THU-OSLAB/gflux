//! Linux host process supervision: terminal handoff, signal forwarding and result.
use std::fs;
use std::io::{self, Write};
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::process::Command;
use std::time::Duration;
#[cfg(test)]
use std::time::Instant as StdInstant;

#[cfg(test)]
use gflux_abi::linux::guest_image;
use gflux_abi::linux::guest_image::Description;
use gflux_abi::linux::signal;
use platform::Watcher;
use platform::cgroup;
use platform::console::pty;
use platform::process::{OwnedChild, ProcessIdentity, Signal, Signals};
use rustix::stdio::stdin;
use rustix::termios::{OptionalActions, Termios, tcgetattr, tcsetattr};
use tokio::time::{Instant, sleep_until};

use crate::launch::linux::{
    agent,
    boot::boot,
    options::{Options, invalid},
    release_startup_heap,
};
use crate::oci;

struct Terminal(Option<Termios>);
impl Terminal {
    fn acquire(enabled: bool) -> io::Result<Self> {
        if !enabled {
            return Ok(Self(None));
        }
        let saved = tcgetattr(stdin())?;
        let mut raw = saved.clone();
        raw.make_raw();
        tcsetattr(stdin(), OptionalActions::Now, &raw)?;
        Ok(Self(Some(saved)))
    }
}
impl Drop for Terminal {
    fn drop(&mut self) {
        if let Some(saved) = &self.0 {
            let _ = tcsetattr(stdin(), OptionalActions::Now, saved);
        }
    }
}

/// Run the Linux host process under a supervisor that waits for OCI start.
pub async fn run(args: Vec<String>, control: Option<&Path>) -> io::Result<u8> {
    let options = Options::parse(args)?;
    // Register control signals before the host process can report readiness.
    let mut signals = Signals::new()?;
    let executable = fs::canonicalize(&options.executable)?;
    let output = Command::new(&executable)
        .args(["describe", "--kernel"])
        .arg(&options.kernel)
        .output()?;
    if !output.status.success() {
        return Err(io::Error::other(format!(
            "Linux host process ABI probe failed: {}",
            String::from_utf8_lossy(&output.stderr)
        )));
    }
    let description: Description =
        serde_json::from_slice(&output.stdout).map_err(io::Error::other)?;
    let mut prepared = match control {
        Some(directory) => {
            oci::prepare_resources(&options.bundle, None, false, Some(directory), None)?
        }
        None => oci::prepare_resources(&options.bundle, None, false, None, None)?,
    };
    // The supervisor is the process named by --pid-file. It creates or joins
    // the container network namespace before the host process starts, so the
    // caller that adopts /proc/<pid>/ns/net configures the same namespace
    // the guest netdev will use.
    if let (Some(plan), Some(control)) = (&prepared.netns, control) {
        if plan.enter()? {
            fs::File::create_new(control.join(oci::SANDBOX_NETNS))?;
        } else {
            // The explicit path names the host network. Keep its static
            // launch configuration and never transfer its addresses.
            prepared.netns = None;
        }
    }
    let mut agent = control
        .map(|control| {
            agent::listen(
                control
                    .parent()
                    .ok_or_else(|| invalid("missing container directory"))?,
            )
        })
        .transpose()?;
    let (config, trees) = boot(
        &options,
        &prepared,
        &description,
        agent.as_ref().map(AsRawFd::as_raw_fd),
    )?;
    let config_path = prepared.directory.join("boot.json");
    let mut file = fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o400)
        .open(&config_path)?;
    file.write_all(&serde_json::to_vec(&config)?)?;
    file.sync_all()?;
    drop(file);
    let _terminal = Terminal::acquire(prepared.terminal && options.console_socket.is_none())?;
    let mut command = Command::new(executable);
    command.arg("run").arg("--config").arg(&config_path);
    if let Some(socket) = &options.console_socket {
        if !prepared.terminal {
            return Err(invalid("--console-socket requires process.terminal"));
        }
        let (width, height) = prepared.console_size;
        pty::attach(&mut command, socket, width, height)?;
    }
    platform::fd::inherit(&mut command, trees);
    if let Some(listener) = agent.take() {
        platform::fd::inherit(&mut command, vec![listener]);
    }
    let cgroup_lock = match (
        prepared.cgroup_path.as_ref(),
        control.and_then(Path::parent),
    ) {
        (Some(_), Some(state)) => Some(cgroup::lock_state_root(state)?),
        _ => None,
    };
    let mut placement = prepared
        .cgroup_path
        .as_deref()
        .map(|path| cgroup::Placement::prepare(path, prepared.cpu_weight))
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
        let host_process = ProcessIdentity::capture(child.id() as i32)?;
        let path = control
            .parent()
            .ok_or_else(|| invalid("missing container directory"))?
            .join("host-process.json");
        let fd = fs::OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(path)?;
        serde_json::to_writer(fd, &host_process)?;
    }
    release_startup_heap();
    let child_pid = child.id();
    let parent = prepared
        .directory
        .parent()
        .ok_or_else(|| invalid("missing container state directory"))?;
    let mut watch = Some(Watcher::new(&[&prepared.directory, parent])?);
    let mut bootstrap = Instant::now();
    let mut signal_deadline: Option<Instant> = None;
    let result = loop {
        if let Some(error) = prepared.failure()? {
            break Err(io::Error::other(format!(
                "guest init failed: {}",
                error.trim_end()
            )));
        }
        let created = control.is_some()
            && prepared.directory.join("created").exists()
            && !prepared.directory.join("start").exists();
        if created {
            bootstrap = Instant::now();
        }
        // Only bootstrap depends on directory notifications. Once exec has
        // succeeded the child pidfd and signals drive the supervisor.
        if watch.is_some() && prepared.directory.join("started").exists() {
            watch = None;
        }
        let bootstrap_deadline = if watch.is_some() && !created {
            Some(bootstrap + Duration::from_secs(30))
        } else {
            None
        };
        tokio::select! {
            exit = child.wait_exit() => {
                let status = exit?;
                if let Some(error) = prepared.failure()? {
                    break Err(io::Error::other(format!("guest init failed: {}", error.trim_end())));
                }
                break match prepared.result()? {
                    Some(code) if status.code() == Some(code as i32) => Ok(code),
                    _ => Err(io::Error::other(format!(
                        "Linux host process exited without a matching workload result ({status}); control: {}",
                        prepared.directory.display()
                    ))),
                };
            }
            changed = async { watch.as_ref().unwrap().changed().await }, if watch.is_some() => changed?,
            signal = signals.next() => {
                let signal = signal?;
                if signal == Signal::WINCH {
                    continue;
                }
                if signal_deadline.is_some() {
                    break Err(io::Error::new(
                        io::ErrorKind::Interrupted,
                        "repeated supervisor signal",
                    ));
                }
                if let Err(error) = platform::os::queue_signal(
                    child_pid as i32,
                    signal::SIGNAL_DOORBELL,
                    signal::kill_signal(signal.as_raw()) as usize,
                ) {
                    break Err(error);
                }
                signal_deadline = Some(Instant::now() + Duration::from_secs(5));
            }
            _ = sleep_until(bootstrap_deadline.unwrap_or(bootstrap)), if bootstrap_deadline.is_some() => {
                break Err(io::Error::new(
                    io::ErrorKind::TimedOut,
                    "Linux bootstrap timeout",
                ));
            }
            _ = sleep_until(signal_deadline.unwrap_or_else(Instant::now)), if signal_deadline.is_some() => {
                break Err(io::Error::new(
                    io::ErrorKind::Interrupted,
                    "Linux workload did not exit after signal",
                ));
            }
        }
    };
    if result.is_err() {
        child.stop().await;
    }
    result
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicUsize, Ordering};
    static SERIAL: std::sync::Mutex<()> = std::sync::Mutex::new(());
    static NEXT: AtomicUsize = AtomicUsize::new(0);

    fn block_on<F: std::future::Future>(future: F) -> F::Output {
        tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .build()
            .unwrap()
            .block_on(future)
    }

    struct Fixture(PathBuf);
    impl Fixture {
        fn new() -> Self {
            let root = std::env::temp_dir().join(format!(
                "gflux-host-process-test-{}-{}",
                std::process::id(),
                NEXT.fetch_add(1, Ordering::Relaxed)
            ));
            fs::create_dir(&root).unwrap();
            fs::create_dir(root.join("rootfs")).unwrap();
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

    /// Run `test` in a forked child that owns new user and mount namespaces,
    /// where detaching export trees needs no host privilege.
    fn in_private_namespaces(test: impl FnOnce()) {
        let (uid, gid) = unsafe { (libc::geteuid(), libc::getegid()) };
        match unsafe { libc::fork() } {
            0 => {
                let passed = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                    assert_eq!(
                        unsafe { libc::unshare(libc::CLONE_NEWUSER | libc::CLONE_NEWNS) },
                        0
                    );
                    fs::write("/proc/self/setgroups", "deny").unwrap();
                    fs::write("/proc/self/uid_map", format!("0 {uid} 1")).unwrap();
                    fs::write("/proc/self/gid_map", format!("0 {gid} 1")).unwrap();
                    test();
                }))
                .is_ok();
                unsafe { libc::_exit(if passed { 0 } else { 1 }) }
            }
            child => {
                let mut status = 0;
                assert_eq!(unsafe { libc::waitpid(child, &mut status, 0) }, child);
                assert!(libc::WIFEXITED(status) && libc::WEXITSTATUS(status) == 0);
            }
        }
    }

    #[test]
    fn lifecycle_stop_uses_the_dedicated_queued_control_signal() {
        let _guard = SERIAL.lock().unwrap();
        in_private_namespaces(|| {
            let fixture = Fixture::new();
            let root = &fixture.0;
            let executable = root.join("host-process");
            let description = Description {
                magic: guest_image::MAGIC,
                version: guest_image::VERSION,
                arch: guest_image::X86,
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
    control=pathlib.Path(sys.argv[3]).parent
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
                let deadline = StdInstant::now() + Duration::from_secs(5);
                while !watched.exists() {
                    assert!(
                        StdInstant::now() < deadline,
                        "host process never became ready"
                    );
                    std::thread::sleep(Duration::from_millis(5));
                }
                unsafe {
                    libc::raise(libc::SIGTERM);
                }
            });
            let args = vec![
                "--bundle".into(),
                root.display().to_string(),
                "--host-executable".into(),
                executable.display().to_string(),
                "--kernel".into(),
                root.join("kernel").display().to_string(),
                "--init".into(),
                root.join("init").display().to_string(),
                "--host-cpus".into(),
                "1,2".into(),
            ];
            let result = block_on(run(args, None));
            sender.join().unwrap();
            assert_eq!(result.unwrap(), 143);
            fs::remove_dir_all(fs::read_to_string(record).unwrap()).unwrap();
        });
    }

    #[test]
    fn process_contract_requires_both_workload_result_and_host_process_status() {
        let _guard = SERIAL.lock().unwrap();
        in_private_namespaces(|| {
            let fixture = Fixture::new();
            let root = &fixture.0;
            let executable = root.join("host-process");
            let description = Description {
                magic: guest_image::MAGIC,
                version: guest_image::VERSION,
                arch: guest_image::X86,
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
    control=pathlib.Path(sys.argv[3]).parent
    assert (control/'launch.bin').read_bytes().startswith(b'GFLXOCI8')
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
                "--host-executable".into(),
                executable.display().to_string(),
                "--kernel".into(),
                root.join("kernel").display().to_string(),
                "--init".into(),
                root.join("init").display().to_string(),
                "--host-cpus".into(),
                "1,2".into(),
            ];
            assert_eq!(block_on(run(args.clone(), None)).unwrap(), 7);
            let control = fs::read_to_string(&control_record).unwrap();
            fs::remove_dir_all(control).unwrap();
            let script = fs::read_to_string(&executable)
                .unwrap()
                .replace("sys.exit(7)", "sys.exit(0)");
            fs::write(&executable, script).unwrap();
            assert!(
                block_on(run(args, None))
                    .unwrap_err()
                    .to_string()
                    .contains("matching workload result")
            );
            let control = fs::read_to_string(&control_record).unwrap();
            fs::remove_dir_all(control).unwrap();
        });
    }
}
