//! OCI lifecycle CLI for the Linux guest-kernel backend.
#[cfg(target_os = "linux")]
#[path = "gflux-runtime/globals.rs"]
mod globals;
#[cfg(target_os = "linux")]
mod linux {
    use gflux_manager_host::platform::process::ProcessIdentity;
    use serde::{Deserialize, Serialize};
    use serde_json::json;
    use std::env;
    use std::fs::{self, File, OpenOptions};
    use std::io::{self, Write};
    use std::os::fd::AsRawFd;
    use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
    use std::os::unix::process::CommandExt;
    use std::path::{Path, PathBuf};
    use std::process::Command;
    use std::time::{Duration, Instant};

    #[derive(Serialize, Deserialize)]
    struct Process {
        bundle: PathBuf,
        #[serde(flatten)]
        owner: ProcessIdentity,
    }

    fn error(s: &str) -> io::Error {
        io::Error::other(s)
    }

    fn status(control: &Path, p: &Process) -> io::Result<&'static str> {
        if !p.owner.alive()? {
            Ok("stopped")
        } else if control.join("started").try_exists()? {
            Ok("running")
        } else if control.join("created").try_exists()? {
            Ok("created")
        } else {
            Ok("creating")
        }
    }

    fn await_marker(control: &Path, name: &str, p: &Process) -> io::Result<()> {
        let until = Instant::now() + Duration::from_secs(35);
        loop {
            if control.join(name).try_exists()? {
                return Ok(());
            }
            if let Ok(reason) = fs::read_to_string(control.join("failed")) {
                return Err(io::Error::other(reason));
            }
            if !p.owner.alive()? {
                if let Some(dir) = control.parent()
                    && let Ok(reason) = fs::read_to_string(dir.join("supervisor-error"))
                {
                    return Err(io::Error::other(reason));
                }
                return Err(error("container exited during lifecycle transition"));
            }
            if Instant::now() >= until {
                return Err(error("container lifecycle transition timed out"));
            }
            std::thread::sleep(Duration::from_millis(10));
        }
    }

    fn lock(path: &Path) -> io::Result<File> {
        let file = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
            .open(path)?;
        if unsafe { libc::flock(file.as_raw_fd(), libc::LOCK_EX) } != 0 {
            return Err(io::Error::last_os_error());
        }
        let a = file.metadata()?;
        let b = fs::symlink_metadata(path)?;
        if (a.dev(), a.ino()) != (b.dev(), b.ino()) {
            return Err(error("container directory was replaced"));
        }
        Ok(file)
    }

    fn create(dir: &Path, args: &[String]) -> io::Result<()> {
        let mut bundle = env::current_dir()?;
        let mut pidfile = None;
        let mut console_socket = None;
        let mut iter = args.iter();
        while let Some(opt) = iter.next() {
            let val = iter
                .next()
                .ok_or_else(|| error("missing create option value"))?;
            match &**opt {
                "--bundle" | "-b" => bundle = val.into(),
                "--console-socket" if console_socket.is_none() => console_socket = Some(val),
                "--pid-file" => pidfile = Some(PathBuf::from(val)),
                _ => return Err(error("unsupported create option")),
            }
        }
        let bundle = fs::canonicalize(bundle)?;
        let control = dir.join("control");
        let mut cmd = Command::new(env::current_exe()?);
        cmd.arg("__supervise")
            .arg(&control)
            .arg("--bundle")
            .arg(&bundle);
        if let Some(socket) = console_socket {
            // The shim waits for the create command's diagnostic pipe to close.
            // The backend receives its own PTY when the supervisor starts it.
            cmd.arg("--console-socket")
                .arg(socket)
                .stdin(std::process::Stdio::null())
                .stdout(std::process::Stdio::null())
                .stderr(std::process::Stdio::null());
        }
        for (key, option, required) in [
            ("GFLUX_KERNEL", "--kernel", true),
            ("GFLUX_INIT", "--init", true),
            ("GFLUX_RUNTIME", "--runtime", true),
            ("GFLUX_HOST_CPUS", "--host-cpus", true),
            ("GFLUX_LINUX_BACKEND", "--linux-backend", false),
            ("GFLUX_COUNTER_HZ", "--counter-hz", false),
            ("GFLUX_MEMORY_BYTES", "--memory", false),
        ] {
            match env::var_os(key) {
                Some(value) => {
                    cmd.arg(option).arg(value);
                }
                None if required => return Err(io::Error::other(format!("missing {key}"))),
                _ => {}
            }
        }
        fs::DirBuilder::new().mode(0o700).create(dir)?;
        let _guard = lock(dir)?;
        let mut child = match cmd.process_group(0).spawn() {
            Ok(c) => c,
            Err(e) => {
                fs::remove_dir(dir)?;
                return Err(e);
            }
        };
        let result = (|| {
            let pid = child.id() as i32;
            let p = Process {
                bundle,
                owner: ProcessIdentity::capture(pid)?,
            };
            let tmp = dir.join("process.tmp");
            fs::write(&tmp, serde_json::to_vec(&p)?)?;
            fs::rename(tmp, dir.join("process.json"))?;
            await_marker(&control, "created", &p)?;
            if let Some(file) = pidfile {
                let mut fd = OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .mode(0o600)
                    .open(&file)?;
                if let Err(e) = write!(fd, "{pid}") {
                    let _ = fs::remove_file(file);
                    return Err(e);
                }
            }
            Ok(())
        })();
        if result.is_err() {
            let _ = child.kill();
            let _ = child.wait();
            if let Ok(fd) = File::open(dir.join("backend.json")) {
                let backend: ProcessIdentity = serde_json::from_reader(fd)?;
                backend.wait_for_exit(Duration::from_secs(5))?;
            }
            gflux_manager_host::cgroup::cleanup(dir)?;
            fs::remove_dir_all(dir)?;
        }
        result
    }

    pub(super) fn run() -> io::Result<u8> {
        let mut args = env::args().skip(1).peekable();
        if args.peek().is_some_and(|s| s == "__supervise") {
            args.next();
            let control = args.next().ok_or_else(|| error("missing control path"))?;
            let control = Path::new(&control);
            let result = gflux_manager::native::supervise(args.collect(), Some(control));
            if let (Err(reason), Some(dir)) = (&result, control.parent()) {
                let _ = fs::write(dir.join("supervisor-error"), reason.to_string());
            }
            return result;
        }
        let mut global = super::globals::Options::parse(&mut args)?;
        let result = execute(&global.root, args);
        if let Err(reason) = &result {
            global.report(reason)?;
        }
        result
    }

    fn execute(root: &Path, mut args: impl Iterator<Item = String>) -> io::Result<u8> {
        let command = args
            .next()
            .ok_or_else(|| error("expected create, start, state, kill or delete"))?;
        let mut rest: Vec<_> = args.collect();
        if command == "features" && rest.is_empty() {
            println!(
                "{}",
                json!({"ociVersionMin":"1.0.0","ociVersionMax":"1.2.0","hooks":[]})
            );
            return Ok(0);
        }
        if command == "--version" && rest.is_empty() {
            println!("gflux-runtime {}", env!("CARGO_PKG_VERSION"));
            return Ok(0);
        }
        let (id, signal) = if command == "kill" {
            if !(1..=2).contains(&rest.len()) {
                return Err(error("kill requires an id and optional signal"));
            }
            let sig = rest.get(1).cloned().unwrap_or_else(|| "TERM".into());
            (rest.remove(0), Some(sig))
        } else {
            (
                rest.pop().ok_or_else(|| error("missing container id"))?,
                None,
            )
        };
        if id == "."
            || id == ".."
            || id.is_empty()
            || !id
                .bytes()
                .all(|c| c.is_ascii_alphanumeric() || b"-_.".contains(&c))
        {
            return Err(error("invalid container id"));
        }
        if command == "create" {
            fs::DirBuilder::new()
                .recursive(true)
                .mode(0o700)
                .create(&root)?;
        }
        let root = fs::canonicalize(root)?;
        let meta = fs::metadata(&root)?;
        if meta.uid() != unsafe { libc::geteuid() } || meta.mode() & 0o022 != 0 {
            return Err(error(
                "runtime root must be owned by the caller and protected from other writers",
            ));
        }
        let dir = root.join(&id);
        let control = dir.join("control");
        if command == "create" {
            create(&dir, &rest)?;
            return Ok(0);
        }
        let _guard = lock(&dir)?;
        let p: Process = serde_json::from_slice(&fs::read(dir.join("process.json"))?)?;
        let phase = status(&control, &p)?;
        match command.as_str() {
            "state" if rest.is_empty() => {
                let mut state =
                    json!({"ociVersion":"1.2.0","id":id,"status":phase,"bundle":p.bundle});
                if phase != "stopped" {
                    state["pid"] = json!(p.owner.pid);
                }
                let metadata = dir.join("annotations.json");
                if metadata.try_exists()? {
                    let annotations: std::collections::BTreeMap<String, String> =
                        serde_json::from_reader(File::open(metadata)?)?;
                    if !annotations.is_empty() {
                        state["annotations"] = json!(annotations);
                    }
                }
                println!("{state}");
            }
            "start" if rest.is_empty() => {
                if phase != "created" {
                    return Err(error("start requires a created container"));
                }
                OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .mode(0o600)
                    .open(control.join("start"))?;
                await_marker(&control, "started", &p)?;
            }
            "kill" => {
                let sig = match signal.as_deref().unwrap().trim_start_matches("SIG") {
                    "TERM" | "15" => libc::SIGTERM,
                    "KILL" | "9" => libc::SIGKILL,
                    "INT" | "2" => libc::SIGINT,
                    "HUP" | "1" => libc::SIGHUP,
                    _ => return Err(error("unsupported container signal")),
                };
                p.owner.signal(sig)?;
            }
            "delete" if rest.is_empty() || rest == ["--force"] || rest == ["-f"] => {
                if phase != "stopped" {
                    if phase != "created" && rest.is_empty() {
                        return Err(error("cannot delete a running container"));
                    }
                    p.owner.signal(libc::SIGKILL)?;
                    p.owner.wait_for_exit(Duration::from_secs(5))?;
                }
                let backend: ProcessIdentity =
                    serde_json::from_reader(File::open(dir.join("backend.json"))?)?;
                backend.wait_for_exit(Duration::from_secs(5))?;
                gflux_manager_host::cgroup::cleanup(&dir)?;
                fs::remove_dir_all(dir)?;
            }
            _ => return Err(error("unsupported command or arguments")),
        }
        Ok(0)
    }
}
fn main() -> std::process::ExitCode {
    #[cfg(target_os = "linux")]
    match linux::run() {
        Ok(n) => std::process::ExitCode::from(n),
        Err(e) => {
            eprintln!("gflux-runtime: {e}");
            std::process::ExitCode::FAILURE
        }
    }
    #[cfg(not(target_os = "linux"))]
    {
        std::process::ExitCode::FAILURE
    }
}
