//! Replace the forked child with the workload process.
use crate::control;
use crate::credentials;
use crate::devices;
use crate::filesystem;
use crate::host::Host;
use crate::namespace;
use crate::seccomp;
use crate::stdio::Console;
use crate::syscall::{check, string};
use gflux_abi::launch::{self, Launch};
use rustix::fs::Mode;
use rustix::process::{
    Resource, Rlimit, Signal, chdir, chroot, fchdir, set_parent_process_death_signal, setrlimit,
    setsid, umask,
};
use rustix::thread::set_no_new_privs;
use std::io;
use std::os::fd::AsRawFd;

const RESOURCES: [Resource; 16] = [
    Resource::Cpu,
    Resource::Fsize,
    Resource::Data,
    Resource::Stack,
    Resource::Core,
    Resource::Rss,
    Resource::Nproc,
    Resource::Nofile,
    Resource::Memlock,
    Resource::As,
    Resource::Locks,
    Resource::Sigpending,
    Resource::Msgqueue,
    Resource::Nice,
    Resource::Rtprio,
    Resource::Rttime,
];

pub fn exec(
    config: &Launch,
    mode: Host,
    console: &Console,
    diagnostic: i32,
    member: Option<&str>,
    parent: Option<&std::os::fd::OwnedFd>,
) -> io::Result<()> {
    if let Some(score) = config.oom_score_adj {
        std::fs::write("/proc/self/oom_score_adj", score.to_string())?;
    }
    console.dup_child_descriptors()?;
    namespace::enter_mount_namespace()?;
    if let Some(parent) = parent {
        arm_parent_death(parent)?;
    }
    if member.is_some() {
        control::publish(
            "workload.pid",
            &std::fs::read_link("/proc/self")?.to_string_lossy(),
        )?;
    }
    let device_group = if config.devices.is_empty() && member.is_none() {
        None
    } else {
        let group = devices::DeviceGroup::join(member)?;
        if config.namespaces & libc::CLONE_NEWCGROUP as u32 != 0 {
            namespace::enter_cgroup_namespace()?;
        }
        Some(group)
    };
    let cwd = filesystem::setup(config, mode, member)?;
    if let Some(group) = device_group
        && !config.devices.is_empty()
    {
        group.enforce(&config.devices)?;
    }
    setsid().map_err(|error| io::Error::other(format!("application session: {error}")))?;
    if console.terminal() {
        // SAFETY: file descriptor 0 is the open terminal and TIOCSCTTY takes an int argument.
        let result = unsafe { libc::ioctl(0, libc::TIOCSCTTY, 1) };
        check(result as _, "controlling tty")?;
        namespace::set_terminal_size(config.width as u16, config.height as u16)?;
    }
    chdir(c"/gflux-root").map_err(|error| io::Error::other(format!("root cwd: {error}")))?;
    crate::mount::mount(Some(c"."), c"/", None, libc::MS_MOVE, None)?;
    chroot(c".").map_err(|error| io::Error::other(format!("application root: {error}")))?;
    if config.root_propagation != 0 {
        crate::mount::mount(None, c"/", None, config.root_propagation, None)?;
    }
    fchdir(&cwd)?;
    drop(cwd);
    // SAFETY: SIGPIPE is reset to the default disposition before exec; SIG_DFL
    // is a valid handler value for libc's signal interface.
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_DFL);
    }
    restrict(config, &config.seccomp)?;
    if let Some(parent) = parent {
        arm_parent_death(parent)?;
    }
    let handshake = console
        .handshake_write()
        .ok_or_else(|| io::Error::other("handshake write end is missing"))?;
    if diagnostic < 3 || diagnostic >= handshake.as_raw_fd() {
        return Err(io::Error::other("bootstrap descriptor order"));
    }
    for (first, last) in [
        (3, diagnostic as u32 - 1),
        (diagnostic as u32 + 1, handshake.as_raw_fd() as u32 - 1),
        (handshake.as_raw_fd() as u32 + 1, u32::MAX),
    ] {
        if first <= last {
            // SAFETY: close_range takes only integer arguments and no pointers.
            check(
                unsafe { libc::syscall(libc::SYS_close_range, first, last, 0u32) },
                "close inherited descriptors",
            )?;
        }
    }
    let argv = config
        .argv
        .iter()
        .map(|value| string(value))
        .collect::<io::Result<Vec<_>>>()?;
    let mut pointers: Vec<_> = argv.iter().map(|value| value.as_ptr()).collect();
    pointers.push(std::ptr::null());
    let env = config
        .env
        .iter()
        .map(|value| string(value))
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
        control::child_start(handshake)?;
    }
    if config.flags & launch::NO_NEW_PRIVILEGES != 0 {
        seccomp::install(&config.seccomp)?;
    }
    // SAFETY: environment is a live NUL-terminated array of pointers to live C strings.
    unsafe {
        environ = environment.as_mut_ptr();
    }
    // SAFETY: argv contains live C strings and pointers is a null-terminated argv array.
    unsafe {
        libc::execvp(argv[0].as_ptr(), pointers.as_ptr());
    }
    Err(io::Error::last_os_error())
}

/// Apply the OCI process policy to the calling process. The workload and
/// every exec process use this same sequence so their limits, identity,
/// capabilities, umask and seccomp state agree.
pub fn restrict(process: &Launch, seccomp_program: &[u64]) -> io::Result<()> {
    // Resource ceilings precede any OCI seccomp program on both paths, so the
    // external policy cannot block the limits the manager admitted.
    for limit in &process.limits {
        setrlimit(
            RESOURCES[limit.resource as usize],
            Rlimit {
                current: Some(limit.soft),
                maximum: Some(limit.hard),
            },
        )
        .map_err(|error| io::Error::other(format!("resource ceiling: {error}")))?;
    }
    if process.flags & launch::NO_NEW_PRIVILEGES == 0 {
        seccomp::install(seccomp_program)?;
    }
    credentials::prepare(&process.capabilities, process.uid)?;
    credentials::set_identity(process.uid, process.gid, &process.groups)?;
    credentials::apply(&process.capabilities, process.uid)?;
    let _ = umask(Mode::from_bits_retain(process.umask));
    if process.flags & launch::NO_NEW_PRIVILEGES != 0 {
        set_no_new_privs(true)
            .map_err(|error| io::Error::other(format!("no new privileges: {error}")))?;
    }
    Ok(())
}

/// Credential changes can clear PDEATHSIG. A pidfd closes the race if the
/// parent died before this child installed (or reinstalled) the signal.
fn arm_parent_death(parent: &std::os::fd::OwnedFd) -> io::Result<()> {
    set_parent_process_death_signal(Some(Signal::KILL))
        .map_err(|error| io::Error::other(format!("member parent-death signal: {error}")))?;
    let mut wait = rustix::event::PollFd::new(parent, rustix::event::PollFlags::IN);
    let timeout = rustix::event::Timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    match rustix::event::poll(std::slice::from_mut(&mut wait), Some(&timeout)) {
        Ok(0) => Ok(()),
        Ok(_) => Err(io::Error::other("member init exited")),
        Err(error) => Err(io::Error::other(format!("member parent pidfd: {error}"))),
    }
}
