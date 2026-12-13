//! Container lifecycle commands: create, start, state, exec, kill and delete.
use std::collections::BTreeMap;
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Duration;

use platform::cgroup;
use platform::process::ProcessIdentity;
use serde_json::json;

use crate::launch::linux::{self, agent};
use crate::oci::{SANDBOX_NETNS, StartNet, pod, validate};
use crate::runtime::exec::{self, ExecOptions};
use crate::runtime::member;
use crate::runtime::options::Options;
use crate::runtime::signal;
use crate::runtime::state::{Process, await_marker, error, lock, status};

struct CreateOptions {
    bundle: PathBuf,
    pidfile: Option<PathBuf>,
    console_socket: Option<PathBuf>,
}

impl CreateOptions {
    fn parse(args: &[String]) -> io::Result<Self> {
        let mut bundle = None;
        let mut pidfile = None;
        let mut console_socket = None;
        let mut iter = args.iter();
        while let Some(opt) = iter.next() {
            let val = iter
                .next()
                .ok_or_else(|| error("missing create option value"))?;
            match &**opt {
                "--bundle" | "-b" => bundle = Some(PathBuf::from(val)),
                "--console-socket" if console_socket.is_none() => {
                    console_socket = Some(PathBuf::from(val));
                }
                "--pid-file" => pidfile = Some(PathBuf::from(val)),
                _ => return Err(error("unsupported create option")),
            }
        }
        Ok(Self {
            bundle: fs::canonicalize(bundle.unwrap_or(env::current_dir()?))?,
            pidfile,
            console_socket,
        })
    }
}

async fn kill_container(dir: &Path, process: &Process, running: bool) -> io::Result<()> {
    let control = dir.join("control");
    if running
        && let Ok(bytes) = fs::read(control.join("launch.bin"))
        && let Ok(launch) = gflux_abi::launch::Launch::decode(&bytes)
        && launch.flags & gflux_abi::launch::ROOT_OVERLAY != 0
        && agent::kill_workload(dir).is_ok()
        && (process
            .owner
            .wait_for_exit(Duration::from_secs(5))
            .await
            .is_ok()
            || control.join("flushing").try_exists()?)
    {
        return Ok(());
    }
    process.owner.signal(libc::SIGKILL)
}

async fn create_container(
    dir: &Path,
    options: &CreateOptions,
    member: Option<&member::Owner>,
) -> io::Result<()> {
    let control = dir.join("control");
    let mut cmd = Command::new(env::current_exe()?);
    cmd.arg(if member.is_some() {
        "__member"
    } else {
        "__supervise"
    })
    .arg(&control)
    .arg("--bundle")
    .arg(&options.bundle);
    if let Some(socket) = &options.console_socket {
        // The shim waits for the create command's diagnostic pipe to close.
        // The Linux host process receives its own PTY when the supervisor starts it.
        cmd.arg("--console-socket")
            .arg(socket)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
    }
    for (key, option, required) in [
        ("GFLUX_KERNEL", "--kernel", true),
        ("GFLUX_INIT", "--init", true),
        ("GFLUX_HOST_CPUS", "--host-cpus", true),
        ("GFLUX_HOST_EXECUTABLE", "--host-executable", false),
        ("GFLUX_COUNTER_HZ", "--counter-hz", false),
        ("GFLUX_MEMORY_BYTES", "--memory", false),
        ("GFLUX_NET_IFNAME", "--net-ifname", false),
        ("GFLUX_NET_ADDR", "--net-addr", false),
        ("GFLUX_NET_GATEWAY", "--net-gateway", false),
    ] {
        if member.is_some() {
            break;
        }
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
    if let Some(owner) = member
        && let Err(e) = owner.save(dir)
    {
        fs::remove_dir_all(dir)?;
        return Err(e);
    }
    if member.is_none() || options.console_socket.is_none() {
        cmd.process_group(0);
    }
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            fs::remove_dir_all(dir)?;
            return Err(e);
        }
    };
    let result: io::Result<()> = async {
        let pid = child.id() as i32;
        let p = Process {
            bundle: options.bundle.clone(),
            owner: ProcessIdentity::capture(pid)?,
        };
        let tmp = dir.join("process.tmp");
        fs::write(&tmp, serde_json::to_vec(&p)?)?;
        fs::rename(tmp, dir.join("process.json"))?;
        await_marker(&control, "created", &p).await?;
        if let Some(file) = &options.pidfile {
            let mut fd = OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(file)?;
            if let Err(e) = write!(fd, "{pid}") {
                let _ = fs::remove_file(file);
                return Err(e);
            }
        }
        Ok(())
    }
    .await;
    if result.is_err() {
        let _ = child.kill();
        let _ = child.wait();
        if let Ok(fd) = File::open(dir.join("host-process.json")) {
            let host_process: ProcessIdentity = serde_json::from_reader(fd)?;
            host_process.wait_for_exit(Duration::from_secs(5)).await?;
        }
        if let Some(owner) = member {
            owner.withdraw(dir)?;
        }
        cgroup::cleanup(dir)?;
        fs::remove_dir_all(dir)?;
    }
    result
}

/// Run one lifecycle command using the options the shim passed.
pub async fn run() -> io::Result<u8> {
    let mut args = env::args().skip(1).peekable();
    if args.peek().is_some_and(|s| s == "__member") {
        args.next();
        let control = PathBuf::from(
            args.next()
                .ok_or_else(|| error("missing member control path"))?,
        );
        let dir = control
            .parent()
            .ok_or_else(|| error("missing member state directory"))?;
        let args: Vec<_> = args.collect();
        let result = {
            let options = CreateOptions::parse(&args)?;
            let owner = member::Owner::load(dir)?.ok_or_else(|| error("missing Pod owner"))?;
            owner
                .supervise(dir, &options.bundle, options.console_socket.as_deref())
                .await
        };
        if let Err(e) = &result {
            let _ = fs::write(dir.join("supervisor-error"), e.to_string());
        }
        return result;
    }
    if args.peek().is_some_and(|s| s == "__supervise") {
        args.next();
        let control = args.next().ok_or_else(|| error("missing control path"))?;
        let control = Path::new(&control);
        let result = linux::supervise(args.collect(), Some(control)).await;
        if let (Err(reason), Some(dir)) = (&result, control.parent()) {
            let mut message = reason.to_string();
            if let Ok(console) = fs::read_to_string(dir.join("console.log")) {
                message.push('\n');
                message.push_str(&console);
            }
            let _ = fs::write(dir.join("supervisor-error"), message);
        }
        return result;
    }
    if args.peek().is_some_and(|s| s == "__exec") {
        args.next();
        return exec::proxy(args.collect()).await;
    }
    let mut options = Options::parse(&mut args)?;
    let result = execute(&options.root, args).await;
    if let Err(reason) = &result {
        options.report(reason)?;
    }
    result
}

async fn execute(root: &Path, mut args: impl Iterator<Item = String>) -> io::Result<u8> {
    let command = args
        .next()
        .ok_or_else(|| error("expected create, start, state, exec, kill or delete"))?;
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
        // Every container process is the workload's descendant, so --all
        // signals the same workload.
        rest.retain(|arg| arg != "--all" && arg != "-a");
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
    if !pod::valid_id(&id) {
        return Err(error("invalid container id"));
    }
    let delete = command == "delete" && (rest.is_empty() || rest == ["--force"] || rest == ["-f"]);
    let creating = (command == "create")
        .then(|| CreateOptions::parse(&rest))
        .transpose()?;
    if let Some(options) = &creating {
        // Admission of the OCI document happens before any runtime directory,
        // lock or supervisor process is created.
        validate(&options.bundle)?;
    }
    if command == "create" {
        fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(root)?;
    }
    let root = match fs::canonicalize(root) {
        Ok(root) => root,
        Err(e) if delete && e.kind() == io::ErrorKind::NotFound => return Ok(0),
        Err(e) => return Err(e),
    };
    let meta = fs::metadata(&root)?;
    if meta.uid() != rustix::process::geteuid().as_raw() || meta.mode() & 0o022 != 0 {
        return Err(error(
            "runtime root must be owned by the caller and protected from other writers",
        ));
    }
    let dir = root.join(&id);
    let control = dir.join("control");
    if let Some(options) = &creating {
        if let Some(id) = pod::owner(&options.bundle, &id)? {
            let sandbox = root.join(id);
            let _pod_guard = lock(&sandbox)?;
            let owner = member::Owner::running(&sandbox)?;
            create_container(&dir, options, Some(&owner)).await?;
        } else {
            create_container(&dir, options, None).await?;
        }
        return Ok(0);
    }
    // containerd deletes the task and then repeats `delete --force` while it
    // cleans up the dead shim. The task delete removes this directory, so a
    // repeated delete is a no-op instead of "No such file or directory".
    if delete && !dir.try_exists()? {
        return Ok(0);
    }
    let guard = lock(&dir)?;
    let p: Process = serde_json::from_slice(&fs::read(dir.join("process.json"))?)?;
    let member = member::Owner::load(&dir)?;
    let phase = status(&control, &p)?;
    match command.as_str() {
        "exec" => {
            let options = ExecOptions::parse(&rest)?;
            if phase != "running" {
                return Err(error("exec requires a running container"));
            }
            return exec::exec(&dir, &options, guard).await;
        }
        "state" if rest.is_empty() => {
            let mut state = json!({"ociVersion":"1.2.0","id":id,"status":phase,"bundle":p.bundle});
            if phase != "stopped" {
                state["pid"] = json!(p.owner.pid);
            }
            let metadata = dir.join("annotations.json");
            if metadata.try_exists()? {
                let annotations: BTreeMap<String, String> =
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
            let mut network = if control.join(SANDBOX_NETNS).try_exists()? {
                Some(StartNet::open(&p.owner)?)
            } else {
                None
            };
            let mut released = false;
            let result = async {
                if let Some(network) = network.as_mut() {
                    network.publish(&control)?;
                    network.remove_addresses()?;
                }
                OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .mode(0o600)
                    .open(control.join("start"))?;
                released = true;
                await_marker(&control, "started", &p).await
            }
            .await;
            if let Err(reason) = result {
                if released {
                    // A timed-out init must lose access to the veth before
                    // we restore its addresses to the host namespace.
                    if let Err(error) = p.owner.signal(libc::SIGKILL)
                        && p.owner.alive()?
                    {
                        return Err(error);
                    }
                    if member.is_none() {
                        let host: ProcessIdentity =
                            serde_json::from_reader(File::open(dir.join("host-process.json"))?)?;
                        host.wait_for_exit(Duration::from_secs(5)).await?;
                    }
                }
                if let Some(network) = network.as_mut()
                    && let Err(restore) = network.restore_addresses()
                {
                    return Err(io::Error::other(format!(
                        "{reason}; restoring the container network addresses failed: {restore}"
                    )));
                }
                return Err(reason);
            }
        }
        "kill" => {
            let sig = signal::parse(signal.as_deref().unwrap())?;
            if sig == libc::SIGKILL {
                kill_container(&dir, &p, phase == "running" && member.is_none()).await?;
            } else if member.is_some() {
                p.owner.signal(sig)?;
            } else {
                let host_process: ProcessIdentity =
                    serde_json::from_reader(File::open(dir.join("host-process.json"))?)?;
                signal::forward(&host_process, sig)?;
            }
        }
        "delete" if delete => {
            if phase != "stopped" {
                if phase != "created" && rest.is_empty() {
                    return Err(error("cannot delete a running container"));
                }
                kill_container(&dir, &p, phase == "running" && member.is_none()).await?;
                p.owner.wait_for_exit(Duration::from_secs(5)).await?;
            }
            if let Some(owner) = member {
                owner.withdraw(&dir)?;
            } else {
                let host_process: ProcessIdentity =
                    serde_json::from_reader(File::open(dir.join("host-process.json"))?)?;
                host_process.wait_for_exit(Duration::from_secs(5)).await?;
                cgroup::cleanup(&dir)?;
            }
            fs::remove_dir_all(dir)?;
        }
        _ => return Err(error("unsupported command or arguments")),
    }
    Ok(0)
}
