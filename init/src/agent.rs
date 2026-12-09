//! Exec agent. Init starts it before creating the workload namespaces, so the
//! agent stays outside the workload's PID, mount, network, IPC, UTS and cgroup
//! namespaces and cgroup. For each host connection it creates one process
//! inside all of them, as `runc exec` does, and relays that process's stdio,
//! signals, window size and exit status.
//!
//! The agent is single-threaded: it moved its PID namespace for children into
//! the workload's, and Linux refuses new threads in that state.
use crate::{control, exec, seccomp};
use gflux_abi::launch::{self, Launch};
use gflux_abi::linux::agent::{ACCEPT, DATA_MAX, DEVICE, MESSAGE_MAX, Message};
use rustix::event::{PollFd, PollFlags, poll};
use rustix::fs::{Mode, OFlags};
use rustix::io::Errno;
use rustix::mount::{FsMountFlags, FsOpenFlags, MountAttrFlags};
use rustix::process::{Pid, PidfdFlags, Signal};
use rustix::pty::OpenptFlags;
use rustix::termios::Winsize;
use rustix::thread::ThreadNameSpaceType;
use std::collections::VecDeque;
use std::ffi::{CString, c_void};
use std::io::{self, BufRead};
use std::os::fd::{AsFd, AsRawFd, BorrowedFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::process::{CommandExt, ExitStatusExt};
use std::process::{Child, Command, Stdio};

/// Records waiting for the runtime before the agent stops reading output.
const QUEUED_RECORDS: usize = 8;

/// Spawned by init; learns the workload process once init has forked it.
pub struct Agent(std::process::ChildStdin);

impl Agent {
    /// Start the agent from this init binary without touching the workload's
    /// control filesystem or streams.
    pub fn spawn() -> io::Result<Self> {
        let stderr = std::fs::OpenOptions::new()
            .write(true)
            .open("/dev/kmsg")
            .map(Stdio::from)
            .unwrap_or_else(|_| Stdio::null());
        let mut child = Command::new("/proc/self/exe")
            .arg("--agent")
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(stderr)
            .spawn()?;
        Ok(Self(child.stdin.take().unwrap()))
    }

    /// Hand over the workload's PID, as seen in init's PID namespace.
    pub fn attach(mut self, workload: i32) -> io::Result<()> {
        use std::io::Write;
        writeln!(self.0, "{workload}")
    }
}

/// `GFLUX_AGENT_ACCEPT`: the device installs a descriptor for one connection.
struct Accept;

// SAFETY: the request takes no argument; a non-negative result is a new
// descriptor owned by the caller.
unsafe impl rustix::ioctl::Ioctl for Accept {
    type Output = OwnedFd;
    const IS_MUTATING: bool = false;

    fn opcode(&self) -> rustix::ioctl::Opcode {
        ACCEPT as _
    }

    fn as_ptr(&mut self) -> *mut c_void {
        std::ptr::null_mut()
    }

    unsafe fn output_from_ptr(
        out: rustix::ioctl::IoctlOutput,
        _: *mut c_void,
    ) -> rustix::io::Result<OwnedFd> {
        // SAFETY: see the impl.
        Ok(unsafe { OwnedFd::from_raw_fd(out) })
    }
}

/// The workload every exec process joins.
struct Workload {
    pid: Pid,
    pidfd: OwnedFd,
    /// The workload root mount, opened before entering its PID namespace.
    root: OwnedFd,
    /// Namespaces the workload created, other than its PID namespace, which
    /// the agent already entered for its children.
    namespaces: ThreadNameSpaceType,
    seccomp: Vec<u64>,
    /// A detached cgroup2 mount used to join the workload's cgroup.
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
        let pidfd = rustix::process::pidfd_open(pid, PidfdFlags::empty())?;
        let root = rustix::fs::open(
            format!("/proc/{pid}/root"),
            OFlags::PATH | OFlags::DIRECTORY | OFlags::CLOEXEC,
            Mode::empty(),
        )?;
        let cgroup_path = std::fs::read_to_string(format!("/proc/{pid}/cgroup"))?
            .lines()
            .find_map(|line| line.strip_prefix("0::"))
            .ok_or_else(|| io::Error::other("workload has no cgroup v2 membership"))?
            .trim_start_matches('/')
            .to_owned();
        let namespaces = ThreadNameSpaceType::from_bits_retain(launch.namespaces);
        if namespaces.contains(ThreadNameSpaceType::PROCESS_ID) {
            rustix::thread::move_into_thread_name_spaces(
                pidfd.as_fd(),
                ThreadNameSpaceType::PROCESS_ID,
            )?;
        }
        let context = rustix::mount::fsopen("cgroup2", FsOpenFlags::FSOPEN_CLOEXEC)?;
        rustix::mount::fsconfig_create(&context)?;
        let cgroups = rustix::mount::fsmount(
            &context,
            FsMountFlags::FSMOUNT_CLOEXEC,
            MountAttrFlags::MOUNT_ATTR_NOSUID
                | MountAttrFlags::MOUNT_ATTR_NODEV
                | MountAttrFlags::MOUNT_ATTR_NOEXEC,
        )?;
        Ok(Self {
            pid,
            pidfd,
            root,
            namespaces: namespaces - ThreadNameSpaceType::PROCESS_ID,
            seccomp: launch.seccomp,
            cgroups,
            cgroup_path: (!cgroup_path.is_empty()).then_some(cgroup_path),
        })
    }

    /// `cgroup.procs` of the workload's current cgroup, or None at the root.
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

    fn spawn(&self, request: &Launch) -> io::Result<Process> {
        // Name a missing working directory before it turns into an exec error.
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
        let terminal = request.flags & launch::TERMINAL != 0;
        let (stdio, input, outputs) = if terminal {
            // The workload's devpts instance, so the process sees its own /dev/pts.
            let master = rustix::fs::open(
                format!("/proc/{}/root/dev/ptmx", self.pid),
                OFlags::RDWR | OFlags::NOCTTY | OFlags::CLOEXEC | OFlags::NONBLOCK,
                Mode::empty(),
            )?;
            rustix::pty::unlockpt(&master)?;
            rustix::termios::tcsetwinsize(
                &master,
                Winsize {
                    ws_row: request.height as u16,
                    ws_col: request.width as u16,
                    ws_xpixel: 0,
                    ws_ypixel: 0,
                },
            )?;
            let slave = rustix::pty::ioctl_tiocgptpeer(
                &master,
                OpenptFlags::RDWR | OpenptFlags::NOCTTY | OpenptFlags::CLOEXEC,
            )?;
            (
                [slave.try_clone()?, slave.try_clone()?, slave],
                master.try_clone()?,
                [Some(master), None],
            )
        } else {
            let pipe = || rustix::pipe::pipe_with(rustix::pipe::PipeFlags::CLOEXEC);
            let (stdin, input) = pipe()?;
            let (stdout_read, stdout) = pipe()?;
            let (stderr_read, stderr) = pipe()?;
            for end in [&input, &stdout_read, &stderr_read] {
                rustix::fs::fcntl_setfl(end, OFlags::NONBLOCK)?;
            }
            (
                [stdin, stdout, stderr],
                input,
                [Some(stdout_read), Some(stderr_read)],
            )
        };
        let cgroup = self.cgroup()?;
        let entry = Entry {
            pidfd: self.pidfd.as_raw_fd(),
            root: self.root.as_raw_fd(),
            cgroup: cgroup.as_ref().map(AsRawFd::as_raw_fd),
            namespaces: self.namespaces,
            cwd: CString::new(request.cwd.as_str())?,
            terminal,
            process: request.clone(),
            seccomp: self.seccomp.clone(),
        };
        let [stdin, stdout, stderr] = stdio;
        let mut command = Command::new(&request.argv[0]);
        command
            .args(&request.argv[1..])
            .env_clear()
            .envs(request.env.iter().filter_map(|entry| entry.split_once('=')))
            .stdin(stdin)
            .stdout(stdout)
            .stderr(stderr);
        // SAFETY: the agent is single-threaded, so the forked child may
        // allocate; Entry::enter only issues syscalls on its own state.
        unsafe { command.pre_exec(move || entry.enter()) };
        let child = command
            .spawn()
            .map_err(|error| describe(&request.argv[0], error))?;
        drop(command);
        drop(cgroup);
        Ok(Process {
            pidfd: rustix::process::pidfd_open(Pid::from_child(&child), PidfdFlags::empty())?,
            child,
            input: Some(input),
            outputs,
            terminal,
        })
    }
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

/// What the forked child does before exec. Descriptors stay open in the agent
/// until `spawn` returns.
struct Entry {
    pidfd: RawFd,
    root: RawFd,
    cgroup: Option<RawFd>,
    namespaces: ThreadNameSpaceType,
    cwd: CString,
    terminal: bool,
    process: Launch,
    seccomp: Vec<u64>,
}

impl Entry {
    fn enter(&self) -> io::Result<()> {
        if let Some(score) = self.process.oom_score_adj {
            std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
        }
        // Join the cgroup while this process still sees the whole hierarchy;
        // entering the cgroup namespace afterwards roots it there.
        if let Some(cgroup) = self.cgroup {
            // SAFETY: see the struct.
            rustix::io::write(unsafe { BorrowedFd::borrow_raw(cgroup) }, b"0")?;
        }
        // SAFETY: see the struct.
        let workload = unsafe { BorrowedFd::borrow_raw(self.pidfd) };
        // Enter the workload namespaces before installing its root. setns does
        // not change the process root or working directory by itself.
        rustix::thread::move_into_thread_name_spaces(workload, self.namespaces)?;
        // The init process leaves the workload root mounted at /gflux-root.
        // Move that mount over / before chrooting, matching the normal exec
        // path and preventing the child from retaining the bootstrap root.
        rustix::process::fchdir(unsafe { BorrowedFd::borrow_raw(self.root) })?;
        crate::mount::mount(Some(c"."), c"/", None, libc::MS_MOVE, None)?;
        rustix::process::chroot(c".")?;
        rustix::process::setsid()?;
        if self.terminal {
            rustix::process::ioctl_tiocsctty(io::stdin())?;
        }
        rustix::process::chdir(self.cwd.as_c_str())?;
        exec::restrict(&self.process, &self.seccomp)?;
        if self.process.flags & launch::NO_NEW_PRIVILEGES != 0 {
            seccomp::install(&self.seccomp)?;
        }
        Ok(())
    }
}

struct Process {
    child: Child,
    pidfd: OwnedFd,
    /// The stdin pipe, or the terminal master.
    input: Option<OwnedFd>,
    /// stdout and stderr pipes, or the terminal master as stdout.
    outputs: [Option<OwnedFd>; 2],
    terminal: bool,
}

impl Process {
    fn exit_status(&mut self) -> io::Result<u8> {
        let status = self.child.wait()?;
        Ok(match status.code() {
            Some(code) => code as u8,
            None => 128 + status.signal().unwrap_or(0) as u8,
        })
    }
}

#[derive(Clone, Copy)]
enum Endpoint {
    Connection,
    Input,
    Output(usize),
    Exit,
}

/// One `runtime exec`: its connection and, after the request, its process.
struct Session {
    /// None after the runtime hung up.
    connection: Option<OwnedFd>,
    process: Option<Process>,
    /// Encoded records waiting for the connection.
    to_host: VecDeque<Vec<u8>>,
    /// Input bytes waiting for the process.
    to_child: Vec<u8>,
    /// The process exited or never started; the last record is queued.
    finished: bool,
}

impl Session {
    fn new(connection: OwnedFd) -> Self {
        Self {
            connection: Some(connection),
            process: None,
            to_host: VecDeque::new(),
            to_child: Vec::new(),
            finished: false,
        }
    }

    fn done(&self) -> bool {
        match &self.connection {
            Some(_) => self.finished && self.to_host.is_empty(),
            None => self.process.is_none(),
        }
    }

    fn interest(&self) -> Vec<(BorrowedFd<'_>, PollFlags, Endpoint)> {
        let mut interest = Vec::new();
        if let Some(connection) = &self.connection {
            let mut flags = PollFlags::empty();
            if !self.finished && self.to_child.is_empty() {
                flags |= PollFlags::IN;
            }
            if !self.to_host.is_empty() {
                flags |= PollFlags::OUT;
            }
            // Unregistered while input backs up: a hangup is noticed afterwards.
            if !flags.is_empty() {
                interest.push((connection.as_fd(), flags, Endpoint::Connection));
            }
        }
        if let Some(process) = &self.process {
            if let Some(input) = &process.input
                && !self.to_child.is_empty()
            {
                interest.push((input.as_fd(), PollFlags::OUT, Endpoint::Input));
            }
            if self.to_host.len() < QUEUED_RECORDS {
                for (stream, output) in process.outputs.iter().enumerate() {
                    if let Some(output) = output {
                        interest.push((output.as_fd(), PollFlags::IN, Endpoint::Output(stream)));
                    }
                }
            }
            interest.push((process.pidfd.as_fd(), PollFlags::IN, Endpoint::Exit));
        }
        interest
    }

    fn service(&mut self, endpoint: Endpoint, workload: &Workload, record: &mut [u8]) {
        match endpoint {
            Endpoint::Connection => {
                self.flush();
                self.receive(workload, record);
            }
            Endpoint::Input => self.feed(),
            Endpoint::Output(stream) => self.drain(stream, record, false),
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
        if let Some(process) = &self.process {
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
                Err(Errno::AGAIN) => return,
                Err(_) => return self.hang_up(),
            }
        }
    }

    fn receive(&mut self, workload: &Workload, record: &mut [u8]) {
        let Some(connection) = &self.connection else {
            return;
        };
        if self.finished || !self.to_child.is_empty() {
            return;
        }
        let length = match rustix::io::read(connection, &mut *record) {
            Ok(0) => return self.hang_up(),
            Ok(length) => length,
            Err(Errno::AGAIN) => return,
            Err(_) => return self.hang_up(),
        };
        match (Message::decode(&record[..length]), &mut self.process) {
            (Ok(Message::Request(bytes)), None) => {
                match Launch::decode(bytes)
                    .map_err(|error| io::Error::other(error.to_string()))
                    .and_then(|request| workload.spawn(&request))
                {
                    Ok(process) => {
                        self.process = Some(process);
                        self.queue(Message::Started);
                    }
                    Err(error) => {
                        self.queue(Message::Failed(&error.to_string()));
                        self.finished = true;
                    }
                }
            }
            (Ok(Message::Input(bytes)), Some(_)) => {
                self.to_child.extend_from_slice(bytes);
                self.feed();
            }
            (Ok(Message::InputClosed), Some(process)) => {
                // A terminal stays open; its master is also the output.
                if !process.terminal {
                    process.input = None;
                }
            }
            (Ok(Message::Signal(signal)), Some(process)) => {
                if (1..=64).contains(&signal) {
                    // SAFETY: a valid signal number sent to another process;
                    // this process's libc never consumes it.
                    let signal = unsafe { Signal::from_raw_unchecked(signal.into()) };
                    let _ = rustix::process::pidfd_send_signal(&process.pidfd, signal);
                }
            }
            (Ok(Message::Resize { width, height }), Some(process)) => {
                if process.terminal
                    && let Some(master) = &process.input
                {
                    let _ = rustix::termios::tcsetwinsize(
                        master,
                        Winsize {
                            ws_row: height,
                            ws_col: width,
                            ws_xpixel: 0,
                            ws_ypixel: 0,
                        },
                    );
                }
            }
            _ => self.hang_up(),
        }
    }

    fn feed(&mut self) {
        let Some(input) = self
            .process
            .as_mut()
            .and_then(|process| process.input.as_ref())
        else {
            self.to_child.clear();
            return;
        };
        match rustix::io::write(input, &self.to_child) {
            Ok(written) => {
                self.to_child.drain(..written);
            }
            Err(Errno::AGAIN) => {}
            Err(_) => {
                // The process closed its stdin; drop what it will never read.
                self.to_child.clear();
                if let Some(process) = &mut self.process {
                    process.input = None;
                }
            }
        }
    }

    /// Move available output into records. With `all`, read until the stream
    /// is empty; otherwise read once.
    fn drain(&mut self, stream: usize, record: &mut [u8], all: bool) {
        loop {
            let Some(output) = self
                .process
                .as_ref()
                .and_then(|process| process.outputs[stream].as_ref())
            else {
                return;
            };
            match rustix::io::read(output, &mut record[..DATA_MAX]) {
                Ok(0) | Err(Errno::IO) => {
                    // EOF, or EIO from a terminal master whose slaves all closed.
                    self.process.as_mut().unwrap().outputs[stream] = None;
                    return;
                }
                Ok(length) => {
                    let data = &record[..length];
                    let message = if stream == 0 {
                        Message::Stdout(data)
                    } else {
                        Message::Stderr(data)
                    };
                    self.to_host
                        .extend(self.connection.is_some().then(|| message.encode()));
                }
                Err(_) => return,
            }
            if !all {
                return;
            }
        }
    }

    fn reap(&mut self, record: &mut [u8]) {
        let Some(process) = &mut self.process else {
            return;
        };
        let status = process.exit_status();
        // Everything the process wrote before exiting is already buffered.
        self.drain(0, record, true);
        self.drain(1, record, true);
        self.process = None;
        self.to_child.clear();
        if !self.finished {
            match status {
                Ok(status) => self.queue(Message::Exit(status)),
                Err(error) => self.queue(Message::Failed(&error.to_string())),
            }
            self.finished = true;
        }
    }
}

/// Serve exec connections until the guest stops.
pub fn run() -> io::Result<std::convert::Infallible> {
    let workload = Workload::attach()?;
    let channel = rustix::fs::open(
        DEVICE,
        OFlags::RDWR | OFlags::CLOEXEC | OFlags::NONBLOCK,
        Mode::empty(),
    )?;
    let mut sessions: Vec<Session> = Vec::new();
    let mut record = vec![0; MESSAGE_MAX];
    loop {
        let mut descriptors = vec![PollFd::new(&channel, PollFlags::IN)];
        let mut owners = vec![None];
        for (index, session) in sessions.iter().enumerate() {
            for (fd, flags, endpoint) in session.interest() {
                descriptors.push(PollFd::from_borrowed_fd(fd, flags));
                owners.push(Some((index, endpoint)));
            }
        }
        poll(&mut descriptors, None)?;
        let ready: Vec<_> = descriptors
            .iter()
            .zip(owners)
            .filter(|(descriptor, _)| !descriptor.revents().is_empty())
            .map(|(_, owner)| owner)
            .collect();
        drop(descriptors);
        for owner in ready {
            match owner {
                // SAFETY: GFLUX_AGENT_ACCEPT on the agent device.
                None => {
                    while let Ok(connection) = unsafe { rustix::ioctl::ioctl(&channel, Accept) } {
                        sessions.push(Session::new(connection));
                    }
                }
                Some((index, endpoint)) => {
                    sessions[index].service(endpoint, &workload, &mut record)
                }
            }
        }
        sessions.retain(|session| !session.done());
    }
}
