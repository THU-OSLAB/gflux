//! Replace the forked child with the workload process.
use crate::stdio::{Console, ConsoleIo, set_terminal_size};
use crate::syscall::{check, string};
use crate::{control, credentials, devices, filesystem, namespace, security};
use gflux_abi::boot::control::{ROOT_MOUNT, WORKLOAD_PID_FILE};
use gflux_abi::launch::{self, Launch};
use rustix::fs::Mode;
use rustix::process::{
    Resource, Rlimit, Signal, chdir, chroot, fchdir, set_parent_process_death_signal, setrlimit,
    setsid, umask,
};
use rustix::thread::{ThreadNameSpaceType, move_into_thread_name_spaces, set_no_new_privs};
use std::io;
use std::os::fd::{AsFd, AsRawFd};

const RESOURCES: [Resource; launch::MAX_RLIMITS] = [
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

/// Configure the post-fork child's mounts, cgroup, security policy, credentials,
/// and descriptors, then `execvp` the workload. Never returns `Ok`.
pub fn exec(
    config: &Launch,
    console: &Console,
    diagnostic: i32,
    member: Option<&str>,
    parent: Option<&std::os::fd::OwnedFd>,
    userns: Option<&std::fs::File>,
    upper: Option<&str>,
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
        // Must run before `filesystem::setup` mounts the container `/proc`:
        // inside that PID-namespace procfs, `/proc/self` resolves to `1`
        // instead of the member's PID in init's namespace that the agent needs.
        control::publish(
            WORKLOAD_PID_FILE,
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
    let cwd = filesystem::setup(config, member, upper)?;
    if let Some(group) = device_group
        && !config.devices.is_empty()
    {
        group.enforce(&config.devices)?;
    }
    let hooks = (config.flags & launch::HOOKS != 0)
        .then(control::create_hooks)
        .transpose()?;
    security::on_exec(config)?;
    setsid().map_err(|error| io::Error::other(format!("application session: {error}")))?;
    if matches!(console.io, ConsoleIo::Terminal) {
        // SAFETY: fd 0 is the opened console TTY; arg 1 steals it from the bootstrap session
        // (rustix::process::ioctl_tiocsctty passes 0 and fails with EPERM here).
        crate::syscall::check(
            unsafe { libc::ioctl(0, libc::TIOCSCTTY, 1) }.into(),
            "controlling tty",
        )?;
        set_terminal_size(io::stdin(), config.width, config.height)?;
    }
    chdir(ROOT_MOUNT).map_err(|error| io::Error::other(format!("root cwd: {error}")))?;
    crate::mount::mount(Some(c"."), c"/", None, libc::MS_MOVE, None)?;
    chroot(c".").map_err(|error| io::Error::other(format!("application root: {error}")))?;
    if config.root_propagation != 0 {
        crate::mount::mount(None, c"/", None, config.root_propagation, None)?;
    }
    fchdir(&cwd)?;
    drop(cwd);
    // SAFETY: restoring SIG_DFL for SIGPIPE uses no handler pointer and is async-signal-safe.
    unsafe {
        libc::signal(libc::SIGPIPE, libc::SIG_DFL);
    }
    if let Some(ns) = userns {
        move_into_thread_name_spaces(ns.as_fd(), ThreadNameSpaceType::USER)
            .map_err(|error| io::Error::other(format!("join workload user namespace: {error}")))?;
    }
    restrict(config, &config.seccomp)?;
    if let Some(parent) = parent {
        arm_parent_death(parent)?;
    }
    let handshake = console.handshake.as_fd();
    let handshake_fd = handshake.as_raw_fd();
    if diagnostic < 3 || handshake_fd < 3 || diagnostic == handshake_fd {
        return Err(io::Error::other("bootstrap descriptor order"));
    }
    let (low, high) = if diagnostic < handshake_fd {
        (diagnostic as u32, handshake_fd as u32)
    } else {
        (handshake_fd as u32, diagnostic as u32)
    };
    for (first, last) in [(3, low - 1), (low + 1, high - 1), (high + 1, u32::MAX)] {
        if first <= last {
            // SAFETY: close_range takes integer bounds only and closes inherited bootstrap fds.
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
    // SAFETY: POSIX libc exports the process environment pointer as `environ`.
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
        security::install_seccomp(&config.seccomp)?;
    }
    // SAFETY: single-threaded pre-exec child; `environment` and `env` stay live through execvp.
    unsafe {
        environ = environment.as_mut_ptr();
    }
    // SAFETY: `argv` and `pointers` hold valid NUL-terminated strings and sentinel for execvp.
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
        // SAFETY: IOPRIO_WHO_PROCESS (1) with pid 0 takes no pointers and sets this task's I/O priority.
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
        security::install_seccomp(seccomp_program)?;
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

/// Credential changes can clear `PR_SET_PDEATHSIG`. Polling `parent` closes the
/// race if the parent died before this child installed (or reinstalled) it.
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
