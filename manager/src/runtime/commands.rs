//! Container lifecycle commands: create, start, state, exec, kill and delete.
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Write};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::Duration;

use gflux_abi::boot::control;
use gflux_hooks::Phase;

use crate::launch::{self, agent};
use crate::oci::{Creation, SANDBOX_NETNS, StartNet, hooks::PostStage, pod};
use crate::platform::cgroup;
use crate::platform::fs::atomic_write;
use crate::platform::process::ProcessIdentity;
use crate::runtime::exec::{self, ExecOptions};
use crate::runtime::options::Options;
use crate::runtime::signal;
use crate::runtime::state::{
    DIAGNOSTIC_MAX, Process, await_marker, error, lock, read_bounded, status,
};
use crate::runtime::transition::{self, Transition, TransitionAction};
use crate::runtime::{member, ownership, recovery};

struct CreateOptions {
    bundle: Option<PathBuf>,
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
            bundle,
            pidfile,
            console_socket,
        })
    }

    fn resolve_bundle(&self) -> io::Result<PathBuf> {
        let path = match &self.bundle {
            Some(path) => path.clone(),
            None => env::current_dir()?,
        };
        fs::canonicalize(path)
    }
}

enum CliCommand {
    Features,
    Version,
    Recover(Option<String>),
    Create { id: String, options: CreateOptions },
    Start(String),
    State(String),
    Exec { id: String, options: ExecOptions },
    Kill { id: String, signal: String },
    Delete { id: String, force: bool },
    Reconcile { id: String, remove: Option<String> },
}

impl CliCommand {
    fn parse(mut args: impl Iterator<Item = String>) -> io::Result<Self> {
        let command = args.next().ok_or_else(|| {
            error("expected create, start, state, exec, kill, delete, recover or reconcile")
        })?;
        let mut rest: Vec<_> = args.collect();
        match command.as_str() {
            "features" => {
                if !rest.is_empty() {
                    return Err(error("features takes no arguments"));
                }
                return Ok(Self::Features);
            }
            "--version" => {
                if !rest.is_empty() {
                    return Err(error("--version takes no arguments"));
                }
                return Ok(Self::Version);
            }
            "recover" => {
                let id = match rest.as_slice() {
                    [] => None,
                    [id] if pod::valid_id(id) => Some(id.clone()),
                    _ => return Err(error("expected recover [ID]")),
                };
                return Ok(Self::Recover(id));
            }
            _ => {}
        }
        let (id, kill_signal) = if command == "kill" {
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
        if id.starts_with('-') || !pod::valid_id(&id) {
            return Err(error("invalid container id"));
        }
        match command.as_str() {
            "create" => Ok(Self::Create {
                id,
                options: CreateOptions::parse(&rest)?,
            }),
            "start" => {
                if !rest.is_empty() {
                    return Err(error("unsupported command or arguments"));
                }
                Ok(Self::Start(id))
            }
            "state" => {
                if !rest.is_empty() {
                    return Err(error("unsupported command or arguments"));
                }
                Ok(Self::State(id))
            }
            "exec" => Ok(Self::Exec {
                id,
                options: ExecOptions::parse(&rest)?,
            }),
            "kill" => Ok(Self::Kill {
                id,
                signal: kill_signal.unwrap(),
            }),
            "delete" => {
                let force = match rest.as_slice() {
                    [] => false,
                    [flag] if flag == "--force" || flag == "-f" => true,
                    _ => return Err(error("expected delete [--force] ID")),
                };
                Ok(Self::Delete { id, force })
            }
            "reconcile" => {
                let remove = match rest.as_slice() {
                    [] => None,
                    [flag, generation] if flag == "--remove" => Some(generation.clone()),
                    _ => return Err(error("expected reconcile [--remove GENERATION] ID")),
                };
                Ok(Self::Reconcile { id, remove })
            }
            _ => Err(error("unsupported command or arguments")),
        }
    }
}

async fn kill_container(dir: &Path, process: &Process, running: bool) -> io::Result<()> {
    let control_dir = dir.join("control");
    if running
        && let Ok(bytes) = fs::read(control_dir.join(control::LAUNCH_FILE))
        && let Ok(launch) = gflux_abi::launch::Launch::decode(&bytes)
        && launch.flags & gflux_abi::launch::ROOT_OVERLAY != 0
        && agent::kill_workload(dir).is_ok()
        && (process
            .owner
            .wait_for_exit(Duration::from_secs(5))
            .await
            .is_ok()
            || control_dir.join(control::MARKER_FLUSHING).try_exists()?)
    {
        return Ok(());
    }
    process.owner.signal(libc::SIGKILL)
}

async fn create_container(
    dir: &Path,
    bundle: &Path,
    options: &CreateOptions,
    plan: Creation,
    member: Option<&member::Owner>,
) -> io::Result<()> {
    let control_dir = dir.join("control");
    let mut cmd = Command::new(env::current_exe()?);
    cmd.arg(if member.is_some() {
        "__member"
    } else {
        "__supervise"
    })
    .arg(&control_dir)
    .arg("--bundle")
    .arg(bundle);
    if let Some(socket) = &options.console_socket {
        // The shim waits for the create command's diagnostic pipe to close.
        // The host process receives its own PTY when the supervisor starts it.
        cmd.arg("--console-socket")
            .arg(socket)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
    }
    if member.is_none() {
        launch::options::append_env_args(&mut cmd)?;
    }
    if member.is_none() || options.console_socket.is_none() {
        cmd.process_group(0);
    }
    let (_guard, mut child, p, hooks) = recovery::publish(dir, plan, member, &mut cmd)?;
    let pid = p.owner.pid;
    let result: io::Result<()> = async {
        if hooks.needs_gate() {
            await_marker(&control_dir, control::MARKER_HOOKS_READY, &p).await?;
            hooks.create(&p.state(Phase::Creating))?;
            File::create_new(control_dir.join(control::MARKER_HOOKS_DONE))?;
        }
        await_marker(&control_dir, control::MARKER_CREATED, &p).await?;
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
    if let Err(reason) = result {
        let _ = child.kill();
        let _ = child.wait();
        if let Err(e) = remove_container(dir, &p, member, None).await {
            return Err(io::Error::new(
                reason.kind(),
                format!("{reason}; create rollback failed: {e}"),
            ));
        }
        return Err(reason);
    }
    Ok(())
}

/// Called under the directory lock after the owner has exited. A failed
/// create may not yet have published the host process record.
async fn remove_container(
    dir: &Path,
    p: &Process,
    member: Option<&member::Owner>,
    network: Option<&mut StartNet>,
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
    let mut network = network?;
    remove_container(dir, p, member, network.as_mut()).await
}

/// Called only for the generation whose command disappeared. Never undo a
/// successful exec, even when its poststart callback has not returned.
async fn resume(dir: &Path, interrupted: transition::Interrupted) -> io::Result<()> {
    let action = interrupted.action;
    if !recovery::published(dir, &interrupted.guard, action == TransitionAction::Create)? {
        return Ok(());
    }
    let control_dir = dir.join("control");
    let p = Process::load(dir)?;
    let network = StartNet::pending(dir, &p.owner, interrupted.namespace);
    let member = member::Owner::load(dir)?;
    let phase = status(&control_dir, &p)?;
    match action {
        TransitionAction::Start if control_dir.join(control::MARKER_STARTED).try_exists()? => {
            // The marker can be published after the earlier status sample.
            // Recheck liveness after observing it before sending a PID.
            if p.owner.alive()? {
                p.notify_post(PostStage::Started, dir, false)?;
            }
            return Ok(());
        }
        TransitionAction::Start if !control_dir.join(control::MARKER_START).try_exists()? => {
            if let Some(mut network) = network? {
                network.restore_addresses(dir)?;
            }
            return Ok(());
        }
        TransitionAction::Create | TransitionAction::Start | TransitionAction::Delete => (),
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
        let control_dir = PathBuf::from(
            args.next()
                .ok_or_else(|| error("missing member control path"))?,
        );
        let dir = control_dir
            .parent()
            .ok_or_else(|| error("missing member state directory"))?;
        recovery::await_publication(dir)?;
        let args: Vec<_> = args.collect();
        let result = {
            let options = CreateOptions::parse(&args)?;
            let bundle = options.resolve_bundle()?;
            let owner = member::Owner::load(dir)?.ok_or_else(|| error("missing Pod owner"))?;
            owner
                .supervise(dir, &bundle, options.console_socket.as_deref())
                .await
        };
        if let Err(e) = &result {
            let _ = write_supervisor_error(dir, &e.to_string());
        }
        return result;
    }
    if args.peek().is_some_and(|s| s == "__supervise") {
        args.next();
        let control_dir = args.next().ok_or_else(|| error("missing control path"))?;
        let control_dir = Path::new(&control_dir);
        recovery::await_publication(
            control_dir
                .parent()
                .ok_or_else(|| error("missing state directory"))?,
        )?;
        let result = launch::supervise(args.collect(), Some(control_dir)).await;
        if let (Err(reason), Some(dir)) = (&result, control_dir.parent()) {
            let mut message = reason.to_string();
            if let Ok(Some(console)) =
                read_bounded(&control_dir.join(control::CONSOLE_LOG_FILE), DIAGNOSTIC_MAX)
                && !console.is_empty()
            {
                message.push('\n');
                message.push_str(&console);
            }
            let _ = write_supervisor_error(dir, &message);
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

fn write_supervisor_error(dir: &Path, message: &str) -> io::Result<()> {
    atomic_write(
        &dir.join(control::SUPERVISOR_ERROR_FILE),
        0o600,
        message.as_bytes(),
        true,
    )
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

enum ContainerOp {
    Start,
    State,
    Exec(ExecOptions),
    Kill(String),
    Delete { force: bool },
    Reconcile { remove: Option<String> },
}

async fn execute(root: &Path, args: impl Iterator<Item = String>) -> io::Result<u8> {
    let (id, op) = match CliCommand::parse(args)? {
        CliCommand::Features => {
            println!("{}", crate::oci::features());
            return Ok(0);
        }
        CliCommand::Version => {
            println!("gflux-runtime {}", env!("CARGO_PKG_VERSION"));
            return Ok(0);
        }
        CliCommand::Recover(id) => {
            recovery::recover(&runtime_root(root)?, id.as_deref())?;
            return Ok(0);
        }
        CliCommand::Create { id, options } => {
            let bundle = options.resolve_bundle()?;
            let mut plan = Creation::read(&bundle, &id)?;
            fs::DirBuilder::new()
                .recursive(true)
                .mode(0o700)
                .create(root)?;
            let root = runtime_root(root)?;
            let dir = root.join(&id);
            if let Some(sandbox_id) = plan.sandbox.take() {
                let sandbox = root.join(sandbox_id);
                let _pod_guard = lock(&sandbox)?;
                let owner = member::Owner::running(&sandbox)?;
                create_container(&dir, &bundle, &options, plan, Some(&owner)).await?;
            } else {
                create_container(&dir, &bundle, &options, plan, None).await?;
            }
            return Ok(0);
        }
        CliCommand::Start(id) => (id, ContainerOp::Start),
        CliCommand::State(id) => (id, ContainerOp::State),
        CliCommand::Exec { id, options } => (id, ContainerOp::Exec(options)),
        CliCommand::Kill { id, signal } => (id, ContainerOp::Kill(signal)),
        CliCommand::Delete { id, force } => (id, ContainerOp::Delete { force }),
        CliCommand::Reconcile { id, remove } => (id, ContainerOp::Reconcile { remove }),
    };

    let delete = matches!(op, ContainerOp::Delete { .. });
    let root = match runtime_root(root) {
        Ok(root) => root,
        Err(e) if delete && e.kind() == io::ErrorKind::NotFound => return Ok(0),
        Err(e) => return Err(e),
    };
    let dir = root.join(&id);
    let control_dir = dir.join("control");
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
    let phase = status(&control_dir, &p)?;
    match op {
        ContainerOp::Exec(options) => {
            if phase != Phase::Running {
                return Err(error("exec requires a running container"));
            }
            return exec::exec(&dir, &options, guard).await;
        }
        ContainerOp::State => {
            println!("{}", serde_json::to_string(&p.state(phase))?);
        }
        ContainerOp::Start => {
            if phase != Phase::Created || control_dir.join(control::MARKER_START).try_exists()? {
                return Err(error("start requires a created container"));
            }
            let mut network = if dir.join(SANDBOX_NETNS).try_exists()? {
                if let Some(mut pending) = StartNet::pending(&dir, &p.owner, None)? {
                    pending.restore_addresses(&dir)?;
                }
                Some(StartNet::open(&p.owner)?)
            } else {
                None
            };
            let _transition =
                Transition::arm(&dir, guard, TransitionAction::Start, network.as_ref())?;
            let mut released = false;
            let result = async {
                if let Some(network) = network.as_mut() {
                    network.publish(&control_dir)?;
                    network.remove_addresses(&dir)?;
                }
                OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .mode(0o600)
                    .open(control_dir.join(control::MARKER_START))?;
                released = true;
                await_marker(&control_dir, control::MARKER_STARTED, &p).await
            }
            .await;
            if let Err(reason) = result {
                if released
                    && control_dir
                        .join(control::MARKER_STARTED)
                        .try_exists()
                        .unwrap_or(false)
                {
                    if p.owner.alive()?
                        && let Err(e) = p.notify_post(PostStage::Started, &dir, false)
                    {
                        eprintln!("gflux-runtime: warning: poststart progress: {e}");
                    }
                    return Ok(0);
                }
                let rollback = if released {
                    match status(&control_dir, &p) {
                        Ok(current) => {
                            stop_and_remove(&dir, &p, member.as_ref(), current, Ok(network)).await
                        }
                        Err(e) => Err(e),
                    }
                } else if let Some(network) = &mut network {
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
            if let Err(e) = p.notify_post(PostStage::Started, &dir, false) {
                eprintln!("gflux-runtime: warning: poststart progress: {e}");
            }
        }
        ContainerOp::Kill(signal) => {
            let sig = signal::parse(&signal)?;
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
        ContainerOp::Delete { force } => {
            if phase != Phase::Stopped && phase != Phase::Created && !force {
                return Err(error("cannot delete a running container"));
            }
            let network = StartNet::pending(&dir, &p.owner, None);
            let _transition = Transition::arm(
                &dir,
                guard,
                TransitionAction::Delete,
                network.as_ref().ok().and_then(Option::as_ref),
            )?;
            stop_and_remove(&dir, &p, member.as_ref(), phase, network).await?;
        }
        ContainerOp::Reconcile { remove } => {
            let report = ownership::Report::inspect(&dir, &guard, &p, phase)?;
            let Some(generation) = remove else {
                println!("{}", serde_json::to_string(&report)?);
                return Ok(0);
            };
            report.require_orphan(&generation)?;
            let network = StartNet::pending(&dir, &p.owner, None);
            let _transition = Transition::arm(
                &dir,
                guard,
                TransitionAction::Delete,
                network.as_ref().ok().and_then(Option::as_ref),
            )?;
            stop_and_remove(&dir, &p, member.as_ref(), phase, network).await?;
        }
    }
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::symlink;
    use std::sync::atomic::{AtomicUsize, Ordering};

    static NEXT: AtomicUsize = AtomicUsize::new(0);

    fn parse(args: &[&str]) -> io::Result<CliCommand> {
        CliCommand::parse(args.iter().map(|s| (*s).to_owned()))
    }

    #[test]
    fn cli_argument_validation_rejects_malformed_flags_and_extra_args() {
        for bad in [
            &[][..],
            &["delete", "--bogus"],
            &["delete", "--bogus", "alpha"],
            &["features", "--extra"],
            &["--version", "--extra"],
            &["state", "--extra", "alpha"],
            &["start", "--extra", "alpha"],
            &["recover", "bad+id"],
            &["recover", "a", "b"],
            &["delete", "bad+id"],
            &["reconcile", "--bogus", "alpha"],
            &["reconcile", "--remove", "alpha"],
            &["kill"],
            &["kill", "a", "TERM", "extra"],
        ] {
            assert!(parse(bad).is_err(), "expected error for {bad:?}");
        }

        assert!(matches!(
            parse(&["features"]).unwrap(),
            CliCommand::Features
        ));
        assert!(matches!(
            parse(&["--version"]).unwrap(),
            CliCommand::Version
        ));
        assert!(matches!(
            parse(&["delete", "--force", "alpha"]).unwrap(),
            CliCommand::Delete { id, force: true } if id == "alpha"
        ));
        assert!(matches!(
            parse(&["kill", "--all", "alpha", "INT"]).unwrap(),
            CliCommand::Kill { id, signal } if id == "alpha" && signal == "INT"
        ));
        assert!(matches!(
            parse(&["reconcile", "--remove", "gen-1", "alpha"]).unwrap(),
            CliCommand::Reconcile { id, remove: Some(generation) } if id == "alpha" && generation == "gen-1"
        ));
    }

    #[test]
    fn supervisor_error_and_read_bounded_enforce_cap_and_nofollow() {
        let dir = std::env::temp_dir().join(format!(
            "gflux-cmd-test-{}-{}",
            std::process::id(),
            NEXT.fetch_add(1, Ordering::Relaxed)
        ));
        fs::create_dir(&dir).unwrap();

        let payload = "E".repeat(128);
        write_supervisor_error(&dir, &payload).unwrap();
        let err_path = dir.join(control::SUPERVISOR_ERROR_FILE);
        assert_eq!(
            read_bounded(&err_path, 256).unwrap().as_deref(),
            Some(payload.as_str())
        );
        assert_eq!(
            read_bounded(&err_path, 16).unwrap().as_deref(),
            Some(&payload[..16])
        );
        assert_eq!(read_bounded(&dir.join("missing"), 64).unwrap(), None);

        // O_NOFOLLOW rejects symlinks.
        let link = dir.join("symlink-diag");
        symlink(&err_path, &link).unwrap();
        assert!(read_bounded(&link, 64).is_err());

        // Non-regular files (directories) are rejected.
        let subdir = dir.join("subdir");
        fs::create_dir(&subdir).unwrap();
        assert!(read_bounded(&subdir, 64).is_err());

        fs::remove_dir_all(&dir).unwrap();
    }
}
