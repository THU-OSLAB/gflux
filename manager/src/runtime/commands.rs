//! Container lifecycle commands: create, start, state, exec, kill and delete.
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Duration;

use gflux_hooks::Phase;
use platform::cgroup;
use platform::process::ProcessIdentity;

use crate::launch::{self, agent};
use crate::oci::{Creation, SANDBOX_NETNS, StartNet, pod};
use crate::runtime::exec::{self, ExecOptions};
use crate::runtime::options::Options;
use crate::runtime::signal;
use crate::runtime::state::{Process, await_marker, error, lock, status};
use crate::runtime::transition::{self, Transition};
use crate::runtime::{member, ownership, recovery};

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
    plan: Creation,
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
    if member.is_none() || options.console_socket.is_none() {
        cmd.process_group(0);
    }
    let (_guard, mut child, p, hooks) = recovery::publish(dir, plan, member, &mut cmd)?;
    let pid = p.owner.pid;
    let result: io::Result<()> = async {
        if hooks.needs_gate() {
            await_marker(&control, "hooks-ready", &p).await?;
            hooks.create(&p.state(Phase::Creating))?;
            File::create_new(control.join("hooks-done"))?;
        }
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
        remove_container(dir, &p, member, None).await?;
    }
    result
}

/// Called under the directory lock after the owner has exited. A failed
/// create may not yet have published the host process record.
async fn remove_container(
    dir: &Path,
    p: &Process,
    member: Option<&member::Owner>,
    network: Option<&StartNet>,
) -> io::Result<()> {
    if let Some(owner) = member {
        owner.withdraw(dir)?;
    } else {
        match File::open(dir.join("host-process.json")) {
            Ok(fd) => {
                let host: ProcessIdentity = serde_json::from_reader(fd)?;
                host.wait_for_exit(Duration::from_secs(5)).await?;
            }
            Err(e) if e.kind() == io::ErrorKind::NotFound => (),
            Err(e) => return Err(e),
        }
    }
    let restored = network.map(|n| n.restore_addresses(dir)).transpose();
    if member.is_none() {
        cgroup::cleanup(dir, &p.boot_id)?;
    }
    restored?;
    recovery::retire(dir, p, false)
}

async fn stop_and_remove(
    dir: &Path,
    p: &Process,
    member: Option<&member::Owner>,
    phase: Phase,
    network: io::Result<Option<StartNet>>,
) -> io::Result<()> {
    if phase != Phase::Stopped {
        if let Err(e) = kill_container(dir, p, phase == Phase::Running && member.is_none()).await
            && p.owner.alive()?
        {
            return Err(e);
        }
        p.owner.wait_for_exit(Duration::from_secs(5)).await?;
    }
    remove_container(dir, p, member, network?.as_ref()).await
}

/// Called only for the generation whose command disappeared. Never undo a
/// successful exec, even when its poststart callback has not returned.
async fn resume(dir: &Path, interrupted: transition::Interrupted) -> io::Result<()> {
    let action = interrupted.action;
    if !recovery::published(dir, &interrupted.guard, action == transition::CREATE)? {
        return Ok(());
    }
    let control = dir.join("control");
    let p = Process::load(dir)?;
    let network = StartNet::pending(dir, &p.owner, interrupted.namespace);
    let member = member::Owner::load(dir)?;
    let phase = status(&control, &p)?;
    match action {
        transition::START if control.join("started").try_exists()? => {
            // The marker can be published after the earlier status sample.
            // Recheck liveness after observing it before sending a PID.
            if p.owner.alive()? {
                p.post_hooks.notify(&p.state(Phase::Running), dir, false)?;
            }
            return Ok(());
        }
        transition::START if !control.join("start").try_exists()? => {
            if let Some(network) = network? {
                network.restore_addresses(dir)?;
            }
            return Ok(());
        }
        transition::CREATE | transition::START | transition::DELETE => (),
        _ => return Err(error("invalid interrupted command")),
    }
    stop_and_remove(dir, &p, member.as_ref(), phase, network).await
}

/// Run one lifecycle command using the options the shim passed.
pub async fn run() -> io::Result<u8> {
    let mut args = env::args().skip(1).peekable();
    if args.peek().is_some_and(|s| s == "__recover") {
        args.next();
        let dir = args
            .next()
            .ok_or_else(|| error("missing recovery directory"))?;
        if let Some(interrupted) = transition::watch()? {
            resume(Path::new(&dir), interrupted).await?;
        }
        return Ok(0);
    }
    if args.peek().is_some_and(|s| s == "__member") {
        args.next();
        let control = PathBuf::from(
            args.next()
                .ok_or_else(|| error("missing member control path"))?,
        );
        let dir = control
            .parent()
            .ok_or_else(|| error("missing member state directory"))?;
        recovery::await_publication(dir)?;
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
        recovery::await_publication(
            control
                .parent()
                .ok_or_else(|| error("missing state directory"))?,
        )?;
        let result = launch::supervise(args.collect(), Some(control)).await;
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

fn runtime_root(path: &Path) -> io::Result<PathBuf> {
    let root = fs::canonicalize(path)?;
    let meta = fs::metadata(&root)?;
    if meta.uid() != rustix::process::geteuid().as_raw() || meta.mode() & 0o022 != 0 {
        return Err(error(
            "runtime root must be owned by the caller and protected from other writers",
        ));
    }
    Ok(root)
}

async fn execute(root: &Path, mut args: impl Iterator<Item = String>) -> io::Result<u8> {
    let command = args.next().ok_or_else(|| {
        error("expected create, start, state, exec, kill, delete, recover or reconcile")
    })?;
    let mut rest: Vec<_> = args.collect();
    if command == "features" && rest.is_empty() {
        println!("{}", crate::oci::features());
        return Ok(0);
    }
    if command == "--version" && rest.is_empty() {
        println!("gflux-runtime {}", env!("CARGO_PKG_VERSION"));
        return Ok(0);
    }
    if command == "recover" {
        let id = match rest.as_slice() {
            [] => None,
            [id] if pod::valid_id(id) => Some(id.as_str()),
            _ => return Err(error("expected recover [ID]")),
        };
        recovery::recover(&runtime_root(root)?, id)?;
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
    let creating = if command == "create" {
        let options = CreateOptions::parse(&rest)?;
        let plan = Creation::read(&options.bundle, &id)?;
        fs::DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(root)?;
        Some((options, plan))
    } else {
        None
    };
    let root = match runtime_root(root) {
        Ok(root) => root,
        Err(e) if delete && e.kind() == io::ErrorKind::NotFound => return Ok(0),
        Err(e) => return Err(e),
    };
    let dir = root.join(&id);
    let control = dir.join("control");
    if let Some((options, mut plan)) = creating {
        if let Some(id) = plan.sandbox.take() {
            let sandbox = root.join(id);
            let _pod_guard = lock(&sandbox)?;
            let owner = member::Owner::running(&sandbox)?;
            create_container(&dir, &options, plan, Some(&owner)).await?;
        } else {
            create_container(&dir, &options, plan, None).await?;
        }
        return Ok(0);
    }
    let guard = if delete {
        let Some(guard) = recovery::lock_delete(&dir)? else {
            return Ok(0);
        };
        guard
    } else {
        lock(&dir)?
    };
    let p = Process::load(&dir)?;
    let member = member::Owner::load(&dir)?;
    let phase = status(&control, &p)?;
    match command.as_str() {
        "exec" => {
            let options = ExecOptions::parse(&rest)?;
            if phase != Phase::Running {
                return Err(error("exec requires a running container"));
            }
            return exec::exec(&dir, &options, guard).await;
        }
        "state" if rest.is_empty() => {
            println!("{}", serde_json::to_string(&p.state(phase))?);
        }
        "start" if rest.is_empty() => {
            if phase != Phase::Created || control.join("start").try_exists()? {
                return Err(error("start requires a created container"));
            }
            let mut network = if dir.join(SANDBOX_NETNS).try_exists()? {
                if let Some(pending) = StartNet::pending(&dir, &p.owner, None)? {
                    pending.restore_addresses(&dir)?;
                }
                Some(StartNet::open(&p.owner)?)
            } else {
                None
            };
            let _transition = Transition::arm(&dir, guard, transition::START, network.as_ref())?;
            let mut released = false;
            let result = async {
                if let Some(network) = network.as_mut() {
                    network.publish(&control)?;
                    network.remove_addresses(&dir)?;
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
                let rollback = if released {
                    stop_and_remove(&dir, &p, member.as_ref(), phase, Ok(network)).await
                } else if let Some(network) = &network {
                    network.restore_addresses(&dir)
                } else {
                    Ok(())
                };
                if let Err(e) = rollback {
                    return Err(io::Error::other(format!(
                        "{reason}; start rollback failed: {e}"
                    )));
                }
                return Err(reason);
            }
            // An acknowledgement failure after exec cannot roll back start.
            if let Err(e) = p.post_hooks.notify(&p.state(Phase::Running), &dir, false) {
                eprintln!("gflux-runtime: warning: poststart progress: {e}");
            }
        }
        "kill" => {
            let sig = signal::parse(signal.as_deref().unwrap())?;
            if sig == libc::SIGKILL {
                kill_container(&dir, &p, phase == Phase::Running && member.is_none()).await?;
            } else if member.is_some() {
                p.owner.signal(sig)?;
            } else {
                let host_process: ProcessIdentity =
                    serde_json::from_reader(File::open(dir.join("host-process.json"))?)?;
                signal::forward(&host_process, sig)?;
            }
        }
        "delete" | "reconcile" => {
            if command == "reconcile" {
                let report = ownership::Report::inspect(&dir, &guard, &p, phase)?;
                match rest.as_slice() {
                    [] => {
                        println!("{}", serde_json::to_string(&report)?);
                        return Ok(0);
                    }
                    [flag, generation] if flag == "--remove" => {
                        report.require_orphan(generation)?
                    }
                    _ => return Err(error("expected reconcile [--remove GENERATION] ID")),
                }
            } else if !delete {
                return Err(error("expected delete [--force] ID"));
            } else if phase != Phase::Stopped && phase != Phase::Created && rest.is_empty() {
                return Err(error("cannot delete a running container"));
            }
            let network = StartNet::pending(&dir, &p.owner, None);
            let _transition = Transition::arm(
                &dir,
                guard,
                transition::DELETE,
                network.as_ref().ok().and_then(Option::as_ref),
            )?;
            stop_and_remove(&dir, &p, member.as_ref(), phase, network).await?;
        }
        _ => return Err(error("unsupported command or arguments")),
    }
    Ok(0)
}
