//! Replace the forked child with the workload process.
use crate::control;
use crate::credentials;
use crate::devices;
use crate::filesystem;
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
    console: &Console,
    diagnostic: i32,
    member: Option<&str>,
    parent: Option<&std::os::fd::OwnedFd>,
    userns: Option<&std::fs::File>,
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
    let limits = (config.flags & launch::GUEST_LIMITS != 0)
        .then(control::resources)
        .transpose()?;
    let device_group = if config.devices.is_empty() && member.is_none() && limits.is_none() {
        None
    } else {
        let group = devices::DeviceGroup::join(member, limits.as_ref())?;
        if config.namespaces & libc::CLONE_NEWCGROUP as u32 != 0 {
            namespace::enter_cgroup_namespace()?;
        }
        Some(group)
    };
    let cwd = filesystem::setup(config, member)?;
    if let Some(group) = device_group
        && !config.devices.is_empty()
    {
        group.enforce(&config.devices)?;
    }
    let hooks = (config.flags & launch::HOOKS != 0)
        .then(control::create_hooks)
        .transpose()?;
    crate::security::on_exec(config)?;
    setsid().map_err(|error| io::Error::other(format!("application session: {error}")))?;
    if console.terminal() {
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
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_DFL);
    }
    if let Some(ns) = userns {
        // SAFETY: the mapped namespace FD stays open until setns returns.
        check(
            unsafe { libc::setns(ns.as_raw_fd(), libc::CLONE_NEWUSER) } as _,
            "join workload user namespace",
        )?;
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
        if let Some(hooks) = hooks {
            let state = hooks
                .identity
                .state(gflux_hooks::Phase::Created, std::process::id() as i32);
            for hook in &hooks.start_container {
                hook.run(&state)?;
            }
        }
    }
    if config.flags & launch::NO_NEW_PRIVILEGES != 0 {
        seccomp::install(&config.seccomp)?;
    }
    unsafe {
        environ = environment.as_mut_ptr();
    }
    unsafe {
        libc::execvp(argv[0].as_ptr(), pointers.as_ptr());
    }
    Err(io::Error::last_os_error())
}

/// Apply the OCI process policy to the calling process. The workload and
/// every exec process use this same sequence so their limits, identity,
/// capabilities, umask and seccomp state agree.
pub fn restrict(process: &Launch, seccomp_program: &[u64]) -> io::Result<()> {
    if let Some(s) = &process.scheduler {
        let attr = libc::sched_attr {
            size: std::mem::size_of::<libc::sched_attr>() as u32,
            sched_policy: s.policy,
            sched_flags: s.flags,
            sched_nice: s.nice,
            sched_priority: s.priority,
            sched_runtime: s.runtime,
            sched_deadline: s.deadline,
            sched_period: s.period,
        };
        // SAFETY: the kernel copies attr synchronously for the calling thread.
        check(
            unsafe { libc::syscall(libc::SYS_sched_setattr, 0, &attr, 0) },
            "sched_setattr",
        )?;
    }
    if let Some(priority) = process.io_priority {
        // IOPRIO_WHO_PROCESS, pid 0 selects this task and its future children.
        check(
            unsafe { libc::syscall(libc::SYS_ioprio_set, 1, 0, priority) },
            "ioprio_set",
        )?;
    }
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
