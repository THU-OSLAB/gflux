//! Container policy executes inside the LibOS. Only manager reads OCI JSON;
//! both execution backends provide resources for the same launch contract.
mod capabilities;
mod devices;
mod filesystem;
mod sys;
mod transport;

use gflux_abi::launch::{self, NO_NEW_PRIVILEGES, TERMINAL};
pub use gflux_abi::launch::{Capabilities, Error, Launch, Mount, ResourceLimit};
use std::ffi::CStr;
use std::io::{self, Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::sync::atomic::{AtomicI32, Ordering};

const CONTROL: &str = "/gflux-control";
static CHILD: AtomicI32 = AtomicI32::new(0);

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum Transport {
    Monitor,
    Linux,
}

impl Transport {
    fn mount_export(self, tag: &str, target: &CStr, flags: u64) -> io::Result<()> {
        self.mount_export_node(tag, target, flags, false)
    }

    fn mount_export_node(self, tag: &str, target: &CStr, flags: u64, file: bool) -> io::Result<()> {
        if tag.is_empty()
            || !tag
                .bytes()
                .all(|byte| byte.is_ascii_alphanumeric() || b"-_".contains(&byte))
        {
            return Err(io::Error::other("invalid export identifier"));
        }
        match self {
            Self::Monitor if file => Err(io::Error::other("file export requires Linux transport")),
            Self::Monitor => sys::mount(
                Some(&sys::string(tag)?),
                target,
                Some(c"virtiofs"),
                flags,
                None,
            ),
            Self::Linux => {
                let suffix = if file { "/file" } else { "" };
                let source = sys::string(&format!("/gflux-exports/{tag}{suffix}"))?;
                sys::bind_mount(&source, target, flags)
            }
        }
    }
}

pub fn decode_launch(bytes: &[u8]) -> Result<Launch, Error> {
    Launch::decode(bytes)
}

fn load() -> io::Result<Launch> {
    let file = std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW | libc::O_NONBLOCK)
        .open(format!("{CONTROL}/launch.bin"))
        .map_err(|error| io::Error::other(format!("open: {error}")))?;
    let mut status: libc::stat = unsafe { std::mem::zeroed() };
    sys::check(
        unsafe { libc::fstat(file.as_raw_fd(), &mut status) } as _,
        "launch fstat",
    )?;
    if status.st_mode & libc::S_IFMT != libc::S_IFREG
        || status.st_size < 8
        || status.st_size as u64 > launch::MAX_BYTES as u64
    {
        return Err(io::Error::other("launch must be a bounded regular file"));
    }
    let mut bytes = Vec::new();
    file.take(launch::MAX_BYTES as u64 + 1)
        .read_to_end(&mut bytes)
        .map_err(|error| io::Error::other(format!("read: {error}")))?;
    decode_launch(&bytes).map_err(|error| io::Error::other(error.to_string()))
}

pub fn publish(name: &str, contents: &str) -> io::Result<()> {
    let temporary = format!("{CONTROL}/{name}.tmp");
    let mut file = std::fs::OpenOptions::new()
        .write(true)
        .create_new(true)
        .mode(0o600)
        .open(&temporary)?;
    file.write_all(contents.as_bytes())?;
    file.sync_all()?;
    drop(file);
    std::fs::rename(temporary, format!("{CONTROL}/{name}"))
}

struct Pipes([[i32; 2]; 3]);
impl Drop for Pipes {
    fn drop(&mut self) {
        for pair in &mut self.0 {
            for fd in pair {
                transport::close(fd);
            }
        }
    }
}
fn pipe() -> io::Result<[i32; 2]> {
    let mut pair = [-1; 2];
    sys::check(
        unsafe { libc::pipe2(pair.as_mut_ptr(), libc::O_CLOEXEC) } as _,
        "pipe",
    )?;
    Ok(pair)
}

extern "C" fn forward(signal: i32) {
    let child = CHILD.load(Ordering::Relaxed);
    if child > 0 {
        unsafe {
            libc::kill(-child, signal);
        }
    }
}

/// Must run as a single-threaded program in the LibOS bootstrap mount view.
/// Linux mode requires the resources mounted by the native backend; monitor
/// mode starts as PID 1 and acquires its resources from named device exports.
pub fn run(mode: Transport) -> io::Result<u8> {
    if mode == Transport::Monitor && unsafe { libc::getpid() } != 1 {
        return Err(io::Error::other("monitor init requires PID 1"));
    }
    if mode == Transport::Linux
        && !std::fs::read_to_string("/proc/self/mountinfo")?
            .lines()
            .any(|line| {
                line.split_whitespace().nth(4) == Some(CONTROL) && line.contains(" - flux_hostfs ")
            })
    {
        return Err(io::Error::other(
            "Linux init requires its backend control mount",
        ));
    }
    let diagnostic = sys::fd(
        unsafe { libc::fcntl(2, libc::F_DUPFD_CLOEXEC, 3) },
        "diagnostic descriptor",
    )?;
    sys::mkdir(CONTROL, 0o700)?;
    if mode == Transport::Monitor {
        mode.mount_export(
            "gflux-control",
            c"/gflux-control",
            libc::MS_NODEV | libc::MS_NOSUID | libc::MS_NOEXEC,
        )?;
    }
    let config = load().map_err(|error| io::Error::other(format!("load launch: {error}")))?;
    if mode == Transport::Linux && config.flags & launch::IMMUTABLE_EXEC != 0 {
        return Err(io::Error::other(
            "immutable executable roots require the monitor image ABI",
        ));
    }
    // Root the workload's cgroup namespace at its final membership.
    let initial_namespaces = if config.devices.is_empty() {
        config.namespaces
    } else {
        config.namespaces & !(libc::CLONE_NEWCGROUP as u32)
    };
    sys::check(
        unsafe { libc::unshare(initial_namespaces as _) } as _,
        "workload namespaces",
    )?;
    if let Some(port) = config.port_start {
        std::fs::write(
            "/proc/sys/net/ipv4/ip_unprivileged_port_start",
            port.to_string(),
        )?;
    }
    if let Some((low, high)) = config.ping_group_range {
        std::fs::write(
            "/proc/sys/net/ipv4/ping_group_range",
            format!("{low} {high}"),
        )?;
    }
    sys::mount(None, c"/", None, libc::MS_REC | libc::MS_PRIVATE, None)?;
    if !config.hostname.is_empty() {
        sys::check(
            unsafe { libc::sethostname(config.hostname.as_ptr().cast(), config.hostname.len()) }
                as _,
            "hostname",
        )?;
    }
    let mut handshake = if config.flags & launch::WAIT_FOR_START != 0 {
        let mut pair = [-1; 2];
        sys::check(
            unsafe {
                libc::socketpair(
                    libc::AF_UNIX,
                    libc::SOCK_STREAM | libc::SOCK_CLOEXEC,
                    0,
                    pair.as_mut_ptr(),
                )
            } as _,
            "start handshake",
        )?;
        pair
    } else {
        pipe()?
    };
    let mut pipes = Pipes([[-1; 2]; 3]);
    let terminal = config.flags & TERMINAL != 0;
    let ports = if mode == Transport::Monitor {
        if terminal {
            transport::ports(&["gflux.terminal"], 0xa7)
                .map_err(|error| io::Error::other(format!("terminal ports: {error}")))?
        } else {
            transport::ports(&["gflux.stdin", "gflux.stdout", "gflux.stderr"], 0xa6)
                .map_err(|error| io::Error::other(format!("stdio ports: {error}")))?
        }
    } else {
        Vec::new()
    };
    if mode == Transport::Linux && !terminal && unsafe { libc::isatty(0) } == 1 {
        let mut attributes = unsafe { std::mem::zeroed() };
        sys::check(
            unsafe { libc::tcgetattr(0, &mut attributes) } as _,
            "bootstrap tty attributes",
        )?;
        unsafe {
            libc::cfmakeraw(&mut attributes);
        }
        sys::check(
            unsafe { libc::tcsetattr(0, libc::TCSANOW, &attributes) } as _,
            "bootstrap byte streams",
        )?;
    }
    let tty = if terminal && mode == Transport::Monitor {
        Some(transport::terminal_device()?)
    } else {
        None
    };
    if !terminal {
        for pair in &mut pipes.0 {
            *pair = pipe()?;
        }
    }
    let child = sys::check(unsafe { libc::fork() } as _, "application fork")? as i32;
    if child == 0 {
        transport::close(&mut handshake[0]);
        let result = child_exec(
            &config,
            mode,
            &pipes.0,
            tty.as_ref().map(AsRawFd::as_raw_fd),
            diagnostic.as_raw_fd(),
            handshake[1],
        );
        if let Err(error) = result {
            let message = format!("[gflux-oci] failed: {error}\n");
            unsafe {
                libc::write(
                    diagnostic.as_raw_fd(),
                    message.as_ptr().cast(),
                    message.len(),
                );
                libc::write(handshake[1], b"E".as_ptr().cast(), 1);
                libc::_exit(126);
            }
        }
        unsafe {
            libc::_exit(126);
        }
    }
    if mode == Transport::Linux {
        CHILD.store(child, Ordering::Relaxed);
        for signal in [libc::SIGTERM, libc::SIGINT, libc::SIGHUP] {
            let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
            action.sa_sigaction = forward as *const () as usize;
            action.sa_flags = libc::SA_RESTART;
            sys::check(
                unsafe { libc::sigaction(signal, &action, std::ptr::null_mut()) } as _,
                "init signal forwarding",
            )?;
        }
    }
    transport::close(&mut handshake[1]);
    if !terminal {
        transport::close(&mut pipes.0[0][0]);
        transport::close(&mut pipes.0[1][1]);
        transport::close(&mut pipes.0[2][1]);
    }
    if config.flags & launch::WAIT_FOR_START != 0 {
        await_start(handshake[0])?;
    }
    let mut byte = 0u8;
    let got = loop {
        let got = unsafe { libc::read(handshake[0], (&mut byte as *mut u8).cast(), 1) };
        if got < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        break got;
    };
    transport::close(&mut handshake[0]);
    if got != 0 {
        return Err(io::Error::other("application setup or exec failed"));
    }
    publish("started", "started\n")?;
    let status = match mode {
        Transport::Linux if terminal => transport::reap(child)?,
        Transport::Linux => transport::raw_wait(child, [0, 1, 2], &mut pipes.0)?,
        Transport::Monitor if terminal => {
            transport::terminal_wait(child, &ports[0], tty.as_ref().unwrap())?
        }
        Transport::Monitor => transport::stream_wait(child, &ports, &mut pipes.0)?,
    };
    CHILD.store(0, Ordering::Relaxed);
    let status = if libc::WIFEXITED(status) {
        libc::WEXITSTATUS(status)
    } else {
        128 + libc::WTERMSIG(status)
    } as u8;
    unsafe {
        libc::sync();
    }
    publish("result", &format!("exit {status}\n"))?;
    Ok(status)
}

fn gate_byte(fd: i32, byte: u8, send: bool) -> io::Result<()> {
    let mut value = byte;
    loop {
        let n = unsafe {
            if send {
                libc::send(fd, (&value as *const u8).cast(), 1, libc::MSG_NOSIGNAL)
            } else {
                libc::read(fd, (&mut value as *mut u8).cast(), 1)
            }
        };
        if n == 1 && value == byte {
            return Ok(());
        }
        if n >= 0 {
            return Err(io::Error::other("incomplete application start handshake"));
        }
        let error = io::Error::last_os_error();
        if error.kind() != io::ErrorKind::Interrupted {
            return Err(error);
        }
    }
}

/// The workload's socket remains close-on-exec. EOF after release acknowledges exec.
fn await_start(fd: i32) -> io::Result<()> {
    gate_byte(fd, b'R', false)?;
    publish("created", "created\n")?;
    let mut wait = libc::pollfd {
        fd,
        events: libc::POLLIN,
        revents: 0,
    };
    while !std::path::Path::new("/gflux-control/start").try_exists()? {
        let n = unsafe { libc::poll(&mut wait, 1, 20) };
        if n > 0 {
            return Err(io::Error::other("created process exited before start"));
        }
        if n < 0 && io::Error::last_os_error().kind() != io::ErrorKind::Interrupted {
            return Err(io::Error::last_os_error());
        }
    }
    gate_byte(fd, b'S', true)
}

/// Install the manager-compiled program on the application child only.
fn install_seccomp(program: &[u64]) -> io::Result<()> {
    if program.is_empty() {
        return Ok(());
    }
    let filter = libc::sock_fprog {
        len: program.len().try_into().map_err(io::Error::other)?,
        filter: program.as_ptr().cast::<libc::sock_filter>().cast_mut(),
    };
    // SAFETY: the aligned program slice and filter descriptor remain live until
    // the gr3 kernel copies and verifies the entire classic BPF program.
    sys::check(
        unsafe { libc::syscall(libc::SYS_seccomp, 1u32, 0u32, &filter) },
        "install seccomp filter",
    )?;
    Ok(())
}

fn child_exec(
    config: &Launch,
    mode: Transport,
    pipes: &[[i32; 2]; 3],
    tty: Option<i32>,
    diagnostic: i32,
    handshake: i32,
) -> io::Result<()> {
    if let Some(score) = config.oom_score_adj {
        std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
    }
    let descriptors = if let Some(tty) = tty {
        [tty; 3]
    } else if config.flags & TERMINAL != 0 {
        // Linux installed the gr3 terminal files at bootstrap. Keep their
        // distinct read and write modes when handing them to the workload.
        [0, 1, 2]
    } else {
        [pipes[0][0], pipes[1][1], pipes[2][1]]
    };
    for (target, source) in descriptors.iter().enumerate() {
        sys::check(
            unsafe { libc::dup2(*source, target as _) } as _,
            "application stdio",
        )?;
    }
    sys::check(
        unsafe { libc::unshare(libc::CLONE_NEWNS) } as _,
        "application mount namespace",
    )?;
    let device_group = if config.devices.is_empty() {
        None
    } else {
        let group = devices::DeviceGroup::join()?;
        if config.namespaces & libc::CLONE_NEWCGROUP as u32 != 0 {
            sys::check(
                unsafe { libc::unshare(libc::CLONE_NEWCGROUP) } as _,
                "workload cgroup namespace",
            )?;
        }
        Some(group)
    };
    filesystem::setup(config, mode)?;
    if let Some(group) = device_group {
        group.enforce(&config.devices)?;
    }
    sys::check(unsafe { libc::setsid() } as _, "application session")?;
    if config.flags & TERMINAL != 0 {
        sys::check(
            unsafe { libc::ioctl(0, libc::TIOCSCTTY, 1) } as _,
            "controlling tty",
        )?;
        let size = libc::winsize {
            ws_col: config.width as _,
            ws_row: config.height as _,
            ws_xpixel: 0,
            ws_ypixel: 0,
        };
        sys::check(
            unsafe { libc::ioctl(0, libc::TIOCSWINSZ, &size) } as _,
            "console size",
        )?;
    }
    sys::check(
        unsafe { libc::chdir(c"/gflux-root".as_ptr()) } as _,
        "root cwd",
    )?;
    sys::mount(Some(c"."), c"/", None, libc::MS_MOVE, None)?;
    sys::check(
        unsafe { libc::chroot(c".".as_ptr()) } as _,
        "application root",
    )?;
    sys::check(
        unsafe { libc::chdir(sys::string(&config.cwd)?.as_ptr()) } as _,
        "application cwd",
    )?;
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_DFL);
    }
    if config.flags & NO_NEW_PRIVILEGES == 0 {
        install_seccomp(&config.seccomp)?;
    }
    capabilities::prepare(&config.capabilities, config.uid)?;
    sys::check(
        unsafe { libc::setgroups(config.groups.len(), config.groups.as_ptr()) } as _,
        "supplementary groups",
    )?;
    sys::check(unsafe { libc::setgid(config.gid) } as _, "application gid")?;
    sys::check(unsafe { libc::setuid(config.uid) } as _, "application uid")?;
    capabilities::apply(&config.capabilities, config.uid)?;
    unsafe {
        libc::umask(config.umask);
    }
    for limit in &config.limits {
        let value = libc::rlimit {
            rlim_cur: limit.soft,
            rlim_max: limit.hard,
        };
        sys::check(
            unsafe { libc::setrlimit(limit.resource, &value) } as _,
            "resource ceiling",
        )?;
        let mut actual = libc::rlimit {
            rlim_cur: 0,
            rlim_max: 0,
        };
        sys::check(
            unsafe { libc::getrlimit(limit.resource, &mut actual) } as _,
            "resource ceiling query",
        )?;
        if actual.rlim_cur != limit.soft || actual.rlim_max != limit.hard {
            return Err(io::Error::other("resource ceiling verification failed"));
        }
    }
    if config.flags & NO_NEW_PRIVILEGES != 0 {
        sys::check(
            unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1u64, 0u64, 0u64, 0u64) } as _,
            "no new privileges",
        )?;
    }
    if diagnostic < 3 || diagnostic >= handshake {
        return Err(io::Error::other("bootstrap descriptor order"));
    }
    for (first, last) in [
        (3, diagnostic as u32 - 1),
        (diagnostic as u32 + 1, handshake as u32 - 1),
        (handshake as u32 + 1, u32::MAX),
    ] {
        if first <= last {
            sys::check(
                unsafe { libc::syscall(libc::SYS_close_range, first, last, 0u32) },
                "close inherited descriptors",
            )?;
        }
    }
    let argv = config
        .argv
        .iter()
        .map(|value| sys::string(value))
        .collect::<io::Result<Vec<_>>>()?;
    let mut pointers: Vec<_> = argv.iter().map(|value| value.as_ptr()).collect();
    pointers.push(std::ptr::null());
    let env = config
        .env
        .iter()
        .map(|value| sys::string(value))
        .collect::<io::Result<Vec<_>>>()?;
    let mut environment: Vec<_> = env
        .iter()
        .map(|value| value.as_ptr() as *mut libc::c_char)
        .collect();
    environment.push(std::ptr::null_mut());
    unsafe extern "C" {
        static mut environ: *mut *mut libc::c_char;
    }
    if config.flags & launch::WAIT_FOR_START != 0 {
        gate_byte(handshake, b'R', true)?;
        gate_byte(handshake, b'S', false)?;
    }
    if config.flags & NO_NEW_PRIVILEGES != 0 {
        install_seccomp(&config.seccomp)?;
    }
    unsafe {
        environ = environment.as_mut_ptr();
        libc::execvp(argv[0].as_ptr(), pointers.as_ptr());
    }
    Err(io::Error::last_os_error())
}
