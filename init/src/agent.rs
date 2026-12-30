//! Exec agent. Init starts it before creating the workload namespaces, so the
//! agent stays outside the workload's PID, mount, network, IPC, UTS and cgroup
//! namespaces and cgroup. For each host connection it creates one process
//! inside all of them, as `runc exec` does, and relays stdio, signals, window
//! size and exit status. Single-threaded because `setns(CLONE_NEWPID)` forbids
//! new threads.
use crate::{cgroup, control, exec, member, mount, namespace, reaper, security, stdio};
use gflux_abi::agent::{ACCEPT, DATA_MAX, DEVICE, MESSAGE_MAX, Message};
use gflux_abi::boot::control::{CONTROL_EXPORT, RESOURCES_FILE, WORKLOAD_PID_FILE};
use gflux_abi::launch::{self, Launch};
use gflux_abi::signal::MAX_SIGNAL;
use rustix::event::PollFlags;
use rustix::fs::{Mode, OFlags, ResolveFlags};
use rustix::io::Errno;
use rustix::process::{Pid, PidfdFlags, Signal};
use rustix::pty::OpenptFlags;
use rustix::thread::ThreadNameSpaceType;
use std::collections::VecDeque;
use std::ffi::CString;
use std::io::{self, BufRead, Write};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd};
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::process::{Child, Command, Stdio};

/// Records waiting for the runtime before the agent stops reading output.
const QUEUED_RECORDS: usize = 8;

/// Spawned by init; learns the workload process once it has executed.
pub struct Agent(Option<Child>);

impl Agent {
    /// Start the agent from this init binary without touching the workload's
    /// control filesystem or streams.
    pub fn spawn() -> io::Result<Self> {
        let stderr = std::fs::OpenOptions::new()
            .write(true)
            .open("/dev/kmsg")
            .map(Stdio::from)
            .unwrap_or_else(|_| Stdio::null());
        let child = Command::new("/proc/self/exe")
            .arg("--agent")
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(stderr)
            .spawn()?;
        Ok(Self(Some(child)))
    }

    /// Hand over the workload's PID in init's PID namespace once it has exec'd.
    pub fn attach(&mut self, workload: i32) -> io::Result<()> {
        let child = self
            .0
            .as_mut()
            .ok_or_else(|| io::Error::other("agent already stopped"))?;
        let mut stdin = child
            .stdin
            .take()
            .ok_or_else(|| io::Error::other("agent already attached"))?;
        writeln!(stdin, "{workload}")
    }

    /// Terminate and reap the agent process if it is still running.
    pub fn stop(&mut self) -> io::Result<()> {
        let Some(mut child) = self.0.take() else {
            return Ok(());
        };
        drop(child.stdin.take());
        let _ = child.kill();
        child.wait()?;
        Ok(())
    }
}

impl Drop for Agent {
    fn drop(&mut self) {
        let _ = self.stop();
    }
}

/// Invoke `GFLUX_AGENT_ACCEPT` on the agent device to accept one host connection.
fn accept_connection(channel: BorrowedFd<'_>) -> io::Result<OwnedFd> {
    // SAFETY: `GFLUX_AGENT_ACCEPT` takes no argument; a non-negative return value
    // is a freshly installed file descriptor owned exclusively by the caller.
    let raw = unsafe { libc::ioctl(channel.as_raw_fd(), ACCEPT as _) };
    if raw < 0 {
        Err(io::Error::last_os_error())
    } else {
        // SAFETY: `raw >= 0` is a newly acquired descriptor returned by `GFLUX_AGENT_ACCEPT`.
        Ok(unsafe { OwnedFd::from_raw_fd(raw) })
    }
}

/// Target workload (container or Pod member) that spawned processes join.
struct Workload {
    pidfd: OwnedFd,
    /// Workload root mount, opened before entering its PID namespace.
    root: OwnedFd,
    /// Namespaces the workload created, excluding PID (selected per spawn) and
    /// always including `MOUNT`.
    namespaces: ThreadNameSpaceType,
    seccomp: Vec<u64>,
    /// Detached cgroup2 mount used to join workload or member cgroups.
    cgroups: OwnedFd,
    cgroup_path: Option<String>,
}

impl Workload {
    fn attach() -> io::Result<Self> {
        let launch = control::load()?;
        let mut line = String::new();
        io::stdin().lock().read_line(&mut line)?;
        let pid = line
            .trim()
            .parse()
            .ok()
            .and_then(Pid::from_raw)
            .ok_or_else(|| io::Error::other("init sent no workload PID"))?;
        Self::capture(pid, launch, cgroup::mount_detached()?, None)
    }

    fn capture(
        pid: Pid,
        launch: Launch,
        cgroups: OwnedFd,
        parent: Option<u32>,
    ) -> io::Result<Self> {
        let pidfd = rustix::process::pidfd_open(pid, PidfdFlags::empty())?;
        let root = rustix::fs::open(
            format!("/proc/{pid}/root"),
            OFlags::PATH | OFlags::DIRECTORY | OFlags::CLOEXEC,
            Mode::empty(),
        )?;
        let cgroup_path = std::fs::read_to_string(format!("/proc/{pid}/cgroup"))?
            .lines()
            .find_map(|line| line.strip_prefix("0::"))
            .map(|path| path.trim_start_matches('/').to_owned())
            .filter(|path| !path.is_empty());
        if let Some(parent) = parent {
            let stat = std::fs::read_to_string(format!("/proc/{pid}/stat"))?;
            let ppid = stat
                .rsplit_once(')')
                .and_then(|(_, tail)| tail.split_whitespace().nth(1))
                .and_then(|p| p.parse::<u32>().ok());
            if ppid != Some(parent) {
                return Err(io::Error::other("member workload exited"));
            }
        }
        let namespaces = ThreadNameSpaceType::from_bits_retain(launch.namespaces);
        Ok(Self {
            pidfd,
            root,
            namespaces: (namespaces | ThreadNameSpaceType::MOUNT) - ThreadNameSpaceType::PROCESS_ID,
            seccomp: launch.seccomp,
            cgroups,
            cgroup_path,
        })
    }

    fn member(&self, id: &str, init: u32) -> io::Result<Self> {
        let control_dir = member::exports(id)?.join(CONTROL_EXPORT);
        let pid = std::fs::read_to_string(control_dir.join(WORKLOAD_PID_FILE))?
            .trim()
            .parse()
            .ok()
            .and_then(Pid::from_raw)
            .ok_or_else(|| io::Error::other("invalid member workload PID"))?;
        let mut launch = control::load_from(&control_dir)?;
        launch.namespaces |= (libc::CLONE_NEWIPC | libc::CLONE_NEWUTS | libc::CLONE_NEWNET) as u32;
        Self::capture(pid, launch, self.cgroups.try_clone()?, Some(init))
    }

    fn cgroup(&self) -> io::Result<Option<OwnedFd>> {
        let Some(path) = &self.cgroup_path else {
            return Ok(None);
        };
        Ok(Some(rustix::fs::openat(
            &self.cgroups,
            format!("{path}/cgroup.procs"),
            OFlags::WRONLY | OFlags::CLOEXEC,
            Mode::empty(),
        )?))
    }

    /// Allocate a PTY pair inside `self.root/dev/ptmx` or three non-blocking pipes.
    fn prepare_stdio(&self, console_size: Option<(u16, u16)>) -> io::Result<PreparedStdio> {
        if let Some((width, height)) = console_size {
            let master = rustix::fs::openat2(
                &self.root,
                "dev/ptmx",
                OFlags::RDWR | OFlags::NOCTTY | OFlags::CLOEXEC | OFlags::NONBLOCK,
                Mode::empty(),
                ResolveFlags::IN_ROOT | ResolveFlags::NO_MAGICLINKS,
            )?;
            rustix::pty::unlockpt(&master)?;
            stdio::set_terminal_size(&master, width, height)?;
            let slave = rustix::pty::ioctl_tiocgptpeer(
                &master,
                OpenptFlags::RDWR | OpenptFlags::NOCTTY | OpenptFlags::CLOEXEC,
            )?;
            Ok(PreparedStdio {
                child: [slave.try_clone()?, slave.try_clone()?, slave],
                input: master.try_clone()?,
                outputs: [Some(master), None],
                mode: IoMode::Terminal,
            })
        } else {
            let (pipes, child) = stdio::pipe_ends()?;
            for end in &pipes {
                rustix::fs::fcntl_setfl(end, OFlags::NONBLOCK)?;
            }
            let [input, stdout, stderr] = pipes;
            Ok(PreparedStdio {
                child,
                input,
                outputs: [Some(stdout), Some(stderr)],
                mode: IoMode::Pipes,
            })
        }
    }

    /// Spawn one `runtime exec` process inside this workload's namespaces, root, and cgroup.
    fn spawn_exec(&self, request: Launch) -> io::Result<Process> {
        let cwd = request.cwd.strip_prefix('/').unwrap_or(&request.cwd);
        let cwd = if cwd.is_empty() { "." } else { cwd };
        if rustix::fs::openat(
            &self.root,
            cwd,
            OFlags::PATH | OFlags::DIRECTORY | OFlags::CLOEXEC,
            Mode::empty(),
        )
        .is_err()
        {
            return Err(io::Error::other(format!(
                "chdir to cwd ({:?}) set in config.json failed: no such directory",
                request.cwd
            )));
        }
        let stdio = self.prepare_stdio(request.console_size())?;
        let mut command = Command::new(&request.argv[0]);
        command
            .args(&request.argv[1..])
            .env_clear()
            .envs(request.env.iter().filter_map(|e| e.split_once('=')));
        let entry = Entry {
            pidfd: self.pidfd.try_clone()?,
            root: self.root.try_clone()?,
            cgroup: self.cgroup()?,
            namespaces: self.namespaces,
            cwd: CString::new(request.cwd.as_str())?,
            process: request,
            seccomp: self.seccomp.clone(),
        };
        // SAFETY: the agent is single-threaded and `entry` owns its descriptors.
        unsafe {
            command.pre_exec(move || entry.enter());
        }
        rustix::thread::move_into_thread_name_spaces(
            self.pidfd.as_fd(),
            ThreadNameSpaceType::PROCESS_ID,
        )?;
        finish_spawn(command, stdio, None)
    }

    /// Spawn one Pod member supervisor (`gflux-init --member <id>`) in a new member cgroup.
    fn spawn_member(&self, request: Launch, id: &str) -> io::Result<Process> {
        let stdio = self.prepare_stdio(request.console_size())?;
        let root = member::exports(id)?;
        let policy = serde_json::from_slice(&std::fs::read(
            root.join(CONTROL_EXPORT).join(RESOURCES_FILE),
        )?)?;
        let group = member::Group::create(&self.cgroups, id, &policy)?;
        let mut command = Command::new("/proc/self/exe");
        command.args(["--member", id]);
        let pidfd = self.pidfd.try_clone()?;
        let mut join = self.namespaces
            & ThreadNameSpaceType::from_bits_retain(
                (libc::CLONE_NEWNET | libc::CLONE_NEWIPC | libc::CLONE_NEWUTS) as u32,
            );
        if request.namespaces & libc::CLONE_NEWPID as u32 == 0 {
            join |= ThreadNameSpaceType::PROCESS_ID;
        }
        // SAFETY: the single-threaded agent keeps `pidfd` live until spawn returns.
        unsafe {
            command.pre_exec(move || {
                if !join.is_empty() {
                    rustix::thread::move_into_thread_name_spaces(pidfd.as_fd(), join)?;
                }
                namespace::enter_mount_namespace()?;
                mount::mount(None, c"/", None, libc::MS_REC | libc::MS_PRIVATE, None)?;
                Ok(())
            });
        }
        // Return child PID namespace to the agent's bootstrap namespace.
        let bootstrap = std::fs::File::open("/proc/self/ns/pid")?;
        rustix::thread::move_into_thread_name_spaces(
            bootstrap.as_fd(),
            ThreadNameSpaceType::PROCESS_ID,
        )?;
        finish_spawn(command, stdio, Some(group))
    }
}

struct PreparedStdio {
    child: [OwnedFd; 3],
    input: OwnedFd,
    outputs: [Option<OwnedFd>; 2],
    mode: IoMode,
}

fn finish_spawn(
    mut command: Command,
    stdio: PreparedStdio,
    member_group: Option<member::Group>,
) -> io::Result<Process> {
    let PreparedStdio {
        child: [stdin, stdout, stderr],
        input,
        outputs,
        mode,
    } = stdio;
    command.stdin(stdin).stdout(stdout).stderr(stderr);
    let mut child = command
        .spawn()
        .map_err(|error| describe(&command.get_program().to_string_lossy(), error))?;
    drop(command);
    let pidfd = match rustix::process::pidfd_open(Pid::from_child(&child), PidfdFlags::empty()) {
        Ok(pidfd) => pidfd,
        Err(error) => {
            let _ = child.kill();
            let _ = child.wait();
            return Err(error.into());
        }
    };
    Ok(Process {
        member_group,
        pidfd,
        child,
        input: Some(input),
        outputs,
        mode,
    })
}

/// Phrase exec failures as runc does; Docker maps them to exit codes 126/127.
fn describe(program: &str, error: io::Error) -> io::Error {
    match error.raw_os_error() {
        Some(libc::ENOENT) => io::Error::other(format!(
            "exec: {program:?}: executable file not found in $PATH"
        )),
        Some(libc::EACCES) => io::Error::other(format!("exec: {program:?}: permission denied")),
        _ => io::Error::other(format!("exec: {program:?}: {error}")),
    }
}

/// Pre-exec hook state for an exec child; stays live in the agent until spawn returns.
struct Entry {
    pidfd: OwnedFd,
    root: OwnedFd,
    cgroup: Option<OwnedFd>,
    namespaces: ThreadNameSpaceType,
    cwd: CString,
    process: Launch,
    seccomp: Vec<u64>,
}

impl Entry {
    fn enter(&self) -> io::Result<()> {
        if let Some(score) = self.process.oom_score_adj {
            std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
        }
        if let Some(cgroup) = &self.cgroup {
            rustix::io::write(cgroup, b"0")?;
        }
        security::on_exec(&self.process)?;
        rustix::thread::move_into_thread_name_spaces(self.pidfd.as_fd(), self.namespaces)?;
        rustix::process::fchdir(&self.root)?;
        rustix::process::chroot(c".")?;
        rustix::process::setsid()?;
        if self.process.console_size().is_some() {
            rustix::process::ioctl_tiocsctty(io::stdin())?;
        }
        rustix::process::chdir(self.cwd.as_c_str())?;
        exec::restrict(&self.process, &self.seccomp)?;
        if self.process.flags & launch::NO_NEW_PRIVILEGES != 0 {
            security::install_seccomp(&self.seccomp)?;
        }
        Ok(())
    }
}

#[derive(Clone, Copy, Eq, PartialEq)]
enum IoMode {
    Terminal,
    Pipes,
}

struct Process {
    member_group: Option<member::Group>,
    child: Child,
    pidfd: OwnedFd,
    /// Stdin pipe write end, or PTY master.
    input: Option<OwnedFd>,
    /// Stdout/stderr pipe read ends, or `[Some(master), None]` in terminal mode.
    outputs: [Option<OwnedFd>; 2],
    mode: IoMode,
}

#[derive(Clone, Copy)]
enum Endpoint {
    Connection,
    Input,
    Output(usize),
    Memory,
    Exit,
}

/// Lifecycle state of one agent connection.
enum SessionState {
    /// Awaiting `KillWorkload`, `Member`, `Target`, or `Request`.
    Idle { target: Option<String> },
    /// Relaying stdio, signals, resizes, and OOM events for a live child.
    Running(Process),
    /// Child exited, `KillWorkload` ran, or spawn failed; final record queued.
    Finished,
}

struct Session {
    /// `None` after the runtime hung up.
    connection: Option<OwnedFd>,
    state: SessionState,
    to_host: VecDeque<Vec<u8>>,
    to_child: Vec<u8>,
}

impl Session {
    fn new(connection: OwnedFd) -> Self {
        Self {
            connection: Some(connection),
            state: SessionState::Idle { target: None },
            to_host: VecDeque::new(),
            to_child: Vec::new(),
        }
    }

    fn process(&self) -> Option<&Process> {
        match &self.state {
            SessionState::Running(p) => Some(p),
            _ => None,
        }
    }

    fn process_mut(&mut self) -> Option<&mut Process> {
        match &mut self.state {
            SessionState::Running(p) => Some(p),
            _ => None,
        }
    }

    fn done(&self) -> bool {
        // Keep the socket until the runtime reads Exit and closes its end.
        self.connection.is_none() && !matches!(self.state, SessionState::Running(_))
    }

    fn push_interest(
        &self,
        index: usize,
        descriptors: &mut Vec<libc::pollfd>,
        owners: &mut Vec<Option<(usize, Endpoint)>>,
    ) {
        let mut watch = |fd: BorrowedFd<'_>, flags: PollFlags, endpoint: Endpoint| {
            descriptors.push(libc::pollfd {
                fd: fd.as_raw_fd(),
                events: flags.bits() as libc::c_short,
                revents: 0,
            });
            owners.push(Some((index, endpoint)));
        };
        if let Some(connection) = &self.connection {
            let mut flags = PollFlags::empty();
            if self.to_child.is_empty() {
                flags |= PollFlags::IN;
            }
            if !self.to_host.is_empty() {
                flags |= PollFlags::OUT;
            }
            // Always poll the connection so POLLHUP/POLLERR from a dead runtime is noticed.
            watch(connection.as_fd(), flags, Endpoint::Connection);
        }
        if let Some(process) = self.process() {
            if let Some(input) = &process.input
                && !self.to_child.is_empty()
            {
                watch(input.as_fd(), PollFlags::OUT, Endpoint::Input);
            }
            if self.to_host.len() < QUEUED_RECORDS {
                for (stream, output) in process.outputs.iter().enumerate() {
                    if let Some(output) = output {
                        watch(output.as_fd(), PollFlags::IN, Endpoint::Output(stream));
                    }
                }
                if let Some(file) = process
                    .member_group
                    .as_ref()
                    .and_then(|g| g.memory_events.as_ref())
                {
                    watch(file.as_fd(), PollFlags::PRI, Endpoint::Memory);
                }
            }
            watch(process.pidfd.as_fd(), PollFlags::IN, Endpoint::Exit);
        }
    }

    fn service<'s>(
        &mut self,
        endpoint: Endpoint,
        ready: PollFlags,
        workload: &Workload,
        members: impl Iterator<Item = &'s Session>,
        record: &mut [u8],
    ) {
        match endpoint {
            Endpoint::Connection => {
                let closed = ready.intersects(PollFlags::ERR | PollFlags::HUP | PollFlags::NVAL);
                if closed || ready.contains(PollFlags::OUT) {
                    self.flush();
                }
                if closed || ready.contains(PollFlags::IN) {
                    self.receive(workload, members, record);
                }
                if closed && self.connection.is_some() && !self.to_child.is_empty() {
                    self.hang_up();
                }
            }
            Endpoint::Input => self.feed(),
            Endpoint::Output(stream) => self.drain(stream, record, false),
            Endpoint::Memory => self.memory_event(),
            Endpoint::Exit => self.reap(record),
        }
    }

    fn queue(&mut self, message: Message<'_>) {
        if self.connection.is_some() {
            self.to_host.push_back(message.encode());
        }
    }

    /// The runtime is gone: kill the process, as killing a runc exec process does.
    fn hang_up(&mut self) {
        self.connection = None;
        self.to_host.clear();
        if let Some(process) = self.process() {
            let _ = rustix::process::pidfd_send_signal(&process.pidfd, Signal::KILL);
        }
    }

    fn flush(&mut self) {
        let Some(connection) = &self.connection else {
            return;
        };
        while let Some(front) = self.to_host.front() {
            match rustix::io::write(connection, front) {
                Ok(_) => {
                    self.to_host.pop_front();
                }
                Err(Errno::AGAIN | Errno::INTR) => return,
                Err(_) => return self.hang_up(),
            }
        }
    }

    fn fail(&mut self, error: &io::Error) {
        let message = error.to_string();
        self.queue(Message::Failed(truncate_utf8(&message, DATA_MAX)));
        self.state = SessionState::Finished;
    }

    fn started(&mut self, result: io::Result<Process>) {
        match result {
            Ok(process) => {
                self.state = SessionState::Running(process);
                self.queue(Message::Started);
            }
            Err(e) => self.fail(&e),
        }
    }

    fn receive<'s>(
        &mut self,
        workload: &Workload,
        members: impl Iterator<Item = &'s Session>,
        record: &mut [u8],
    ) {
        let Some(connection) = &self.connection else {
            return;
        };
        if !self.to_child.is_empty() {
            return;
        }
        let length = match rustix::io::read(connection, &mut *record) {
            Ok(0) => return self.hang_up(),
            Ok(length) => length,
            Err(Errno::AGAIN | Errno::INTR) => return,
            Err(_) => return self.hang_up(),
        };
        if matches!(self.state, SessionState::Finished) {
            return;
        }
        match (Message::decode(&record[..length]), &mut self.state) {
            (Ok(Message::KillWorkload), SessionState::Idle { target: None }) => {
                if let Err(e) = rustix::process::pidfd_send_signal(&workload.pidfd, Signal::KILL) {
                    eprintln!("gflux-agent: kill workload: {e}");
                }
                self.state = SessionState::Finished;
            }
            (
                Ok(Message::Target(id)),
                SessionState::Idle {
                    target: target @ None,
                },
            ) => {
                *target = Some(id.to_owned());
            }
            (Ok(Message::Request(bytes)), SessionState::Idle { target }) => {
                let target = target.take();
                let result = Launch::decode(bytes)
                    .map_err(|e| io::Error::other(e.to_string()))
                    .and_then(|request| match target.as_deref() {
                        Some(id) => {
                            let init = members
                                .filter_map(Session::process)
                                .find(|p| p.member_group.as_ref().is_some_and(|g| g.id() == id))
                                .ok_or_else(|| io::Error::other("member is not running"))?;
                            workload.member(id, init.child.id())?.spawn_exec(request)
                        }
                        None => workload.spawn_exec(request),
                    });
                self.started(result);
            }
            (Ok(Message::Member(id)), SessionState::Idle { target: None }) => {
                let result = member::exports(id)
                    .and_then(|root| control::load_from(&root.join(CONTROL_EXPORT)))
                    .and_then(|request| workload.spawn_member(request, id));
                self.started(result);
            }
            (Ok(Message::Input(bytes)), SessionState::Running(_)) => {
                self.to_child.extend_from_slice(bytes);
                self.feed();
            }
            (Ok(Message::InputClosed), SessionState::Running(process)) => {
                // A terminal stays open; its master is also the output.
                if process.mode == IoMode::Pipes {
                    process.input = None;
                }
            }
            (Ok(Message::Signal(signal)), SessionState::Running(process)) => {
                if (1..=MAX_SIGNAL as u8).contains(&signal) {
                    // SAFETY: valid signal number sent to another process.
                    let signal = unsafe { Signal::from_raw_unchecked(signal.into()) };
                    let _ = rustix::process::pidfd_send_signal(&process.pidfd, signal);
                }
            }
            (Ok(Message::Resize { width, height }), SessionState::Running(process)) => {
                if process.mode == IoMode::Terminal
                    && let Some(master) = &process.input
                {
                    let _ = stdio::set_terminal_size(master, width, height);
                }
            }
            _ => self.hang_up(),
        }
    }

    fn feed(&mut self) {
        loop {
            let Some(input) = self.process().and_then(|p| p.input.as_ref()) else {
                self.to_child.clear();
                return;
            };
            match rustix::io::write(input, &self.to_child) {
                Ok(written) => {
                    self.to_child.drain(..written);
                    return;
                }
                Err(Errno::INTR) => continue,
                Err(Errno::AGAIN) => return,
                Err(_) => {
                    self.to_child.clear();
                    if let Some(process) = self.process_mut() {
                        process.input = None;
                    }
                    return;
                }
            }
        }
    }

    /// Move available output into records; with `all`, drain until EOF/EAGAIN.
    fn drain(&mut self, stream: usize, record: &mut [u8], all: bool) {
        loop {
            let Some(output) = self.process().and_then(|p| p.outputs[stream].as_ref()) else {
                return;
            };
            match rustix::io::read(output, &mut record[..DATA_MAX]) {
                Ok(0) | Err(Errno::IO) => {
                    if let Some(process) = self.process_mut() {
                        process.outputs[stream] = None;
                    }
                    return;
                }
                Ok(length) => {
                    let data = &record[..length];
                    self.queue(if stream == 0 {
                        Message::Stdout(data)
                    } else {
                        Message::Stderr(data)
                    });
                }
                Err(Errno::INTR) => continue,
                Err(_) => return,
            }
            if !all {
                return;
            }
        }
    }

    fn memory_event(&mut self) {
        let Some(group) = self.process_mut().and_then(|p| p.member_group.as_mut()) else {
            return;
        };
        match group.take_oom() {
            Ok(true) => self.queue(Message::Oom),
            Ok(false) => (),
            Err(e) => {
                eprintln!("gflux-agent: read member memory.events: {e}");
                group.memory_events = None;
            }
        }
    }

    fn reap(&mut self, record: &mut [u8]) {
        let Some(process) = self.process_mut() else {
            return;
        };
        let status = process
            .child
            .wait()
            .map(|s| reaper::exit_status_code(s.into_raw()));
        // A final OOM and PID exit can become ready in the same poll.
        self.memory_event();
        self.drain(0, record, true);
        self.drain(1, record, true);
        self.state = SessionState::Finished;
        self.to_child.clear();
        match status {
            Ok(code) => self.queue(Message::Exit(code)),
            Err(error) => self.fail(&error),
        }
    }
}

/// Serve exec and Pod member connections until the guest stops.
pub fn run() -> io::Result<std::convert::Infallible> {
    let workload = Workload::attach()?;
    let channel = rustix::fs::open(
        DEVICE,
        OFlags::RDWR | OFlags::CLOEXEC | OFlags::NONBLOCK,
        Mode::empty(),
    )?;
    let mut sessions: Vec<Session> = Vec::new();
    let mut record = vec![0; MESSAGE_MAX];
    let mut descriptors = Vec::new();
    let mut owners = Vec::new();
    let mut ready = Vec::new();
    loop {
        descriptors.clear();
        owners.clear();
        ready.clear();
        descriptors.push(libc::pollfd {
            fd: channel.as_raw_fd(),
            events: PollFlags::IN.bits() as libc::c_short,
            revents: 0,
        });
        owners.push(None);
        for (index, session) in sessions.iter().enumerate() {
            session.push_interest(index, &mut descriptors, &mut owners);
        }
        loop {
            // SAFETY: every fd in `descriptors` stays open in `channel` or `sessions`.
            let rc = unsafe {
                libc::poll(
                    descriptors.as_mut_ptr(),
                    descriptors.len() as libc::nfds_t,
                    -1,
                )
            };
            if rc >= 0 {
                break;
            }
            let error = io::Error::last_os_error();
            if error.kind() != io::ErrorKind::Interrupted {
                return Err(error);
            }
        }
        ready.extend(
            descriptors
                .iter()
                .zip(&owners)
                .filter(|(d, _)| d.revents != 0)
                .map(|(d, &o)| (o, PollFlags::from_bits_retain(d.revents as _))),
        );
        let mut accept_backoff = false;
        for &(owner, events) in &ready {
            match owner {
                None => loop {
                    match accept_connection(channel.as_fd()) {
                        Ok(connection) => sessions.push(Session::new(connection)),
                        Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                        Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                        Err(error) => {
                            eprintln!("gflux-agent: accept: {error}");
                            accept_backoff = true;
                            break;
                        }
                    }
                },
                Some((index, endpoint)) => {
                    let (before, tail) = sessions.split_at_mut(index);
                    let (session, after) = tail.split_first_mut().unwrap();
                    session.service(
                        endpoint,
                        events,
                        &workload,
                        before.iter().chain(after.iter()),
                        &mut record,
                    );
                }
            }
        }
        sessions.retain(|session| !session.done());
        if accept_backoff {
            std::thread::sleep(std::time::Duration::from_millis(50));
        }
    }
}

fn truncate_utf8(text: &str, max_bytes: usize) -> &str {
    if text.len() <= max_bytes {
        return text;
    }
    let mut end = max_bytes;
    while !text.is_char_boundary(end) {
        end -= 1;
    }
    &text[..end]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn truncate_utf8_respects_char_boundaries_and_limit() {
        assert_eq!(truncate_utf8("hello", 5), "hello");
        assert_eq!(truncate_utf8("hello", 3), "hel");
        let s = "你好世界";
        assert_eq!(truncate_utf8(s, 7), "你好");
        assert_eq!(truncate_utf8(s, 6), "你好");
        assert_eq!(truncate_utf8(s, 2), "");
        let huge = "x".repeat(DATA_MAX + 100);
        let truncated = truncate_utf8(&huge, DATA_MAX);
        assert_eq!(truncated.len(), DATA_MAX);
        assert_eq!(Message::Failed(truncated).encode().len(), MESSAGE_MAX);
    }
}
