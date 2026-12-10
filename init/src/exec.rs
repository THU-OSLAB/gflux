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
use std::io;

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
    for (target, source) in console.child_descriptors().iter().enumerate() {
        check(
            unsafe { libc::dup2(*source, target as _) } as _,
            "application stdio",
        )?;
    }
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
    check(unsafe { libc::setsid() } as _, "application session")?;
    if console.terminal() {
        check(
            unsafe { libc::ioctl(0, libc::TIOCSCTTY, 1) } as _,
            "controlling tty",
        )?;
        namespace::set_terminal_size(config.width as u16, config.height as u16)?;
    }
    check(
        unsafe { libc::chdir(c"/gflux-root".as_ptr()) } as _,
        "root cwd",
    )?;
    crate::mount::mount(Some(c"."), c"/", None, libc::MS_MOVE, None)?;
    check(
        unsafe { libc::chroot(c".".as_ptr()) } as _,
        "application root",
    )?;
    if config.root_propagation != 0 {
        crate::mount::mount(None, c"/", None, config.root_propagation, None)?;
    }
    rustix::process::fchdir(&cwd)?;
    drop(cwd);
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
    if diagnostic < 3 || diagnostic >= handshake {
        return Err(io::Error::other("bootstrap descriptor order"));
    }
    for (first, last) in [
        (3, diagnostic as u32 - 1),
        (diagnostic as u32 + 1, handshake as u32 - 1),
        (handshake as u32 + 1, u32::MAX),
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
    }
    if config.flags & launch::NO_NEW_PRIVILEGES != 0 {
        seccomp::install(&config.seccomp)?;
    }
    unsafe {
        environ = environment.as_mut_ptr();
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
        let value = libc::rlimit {
            rlim_cur: limit.soft,
            rlim_max: limit.hard,
        };
        check(
            unsafe { libc::setrlimit(limit.resource, &value) } as _,
            "resource ceiling",
        )?;
    }
    if process.flags & launch::NO_NEW_PRIVILEGES == 0 {
        seccomp::install(seccomp_program)?;
    }
    credentials::prepare(&process.capabilities, process.uid)?;
    credentials::set_identity(process.uid, process.gid, &process.groups)?;
    credentials::apply(&process.capabilities, process.uid)?;
    unsafe {
        libc::umask(process.umask);
    }
    if process.flags & launch::NO_NEW_PRIVILEGES != 0 {
        check(
            unsafe { libc::prctl(libc::PR_SET_NO_NEW_PRIVS, 1u64, 0u64, 0u64, 0u64) } as _,
            "no new privileges",
        )?;
    }
    Ok(())
}

/// Credential changes can clear PDEATHSIG. A pidfd closes the race if the
/// parent died before this child installed (or reinstalled) the signal.
fn arm_parent_death(parent: &std::os::fd::OwnedFd) -> io::Result<()> {
    use std::os::fd::AsRawFd;
    check(
        unsafe { libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGKILL) } as _,
        "member parent-death signal",
    )?;
    let mut p = libc::pollfd {
        fd: parent.as_raw_fd(),
        events: libc::POLLIN,
        revents: 0,
    };
    if check(
        unsafe { libc::poll(&mut p, 1, 0) } as _,
        "member parent pidfd",
    )? != 0
    {
        return Err(io::Error::other("member init exited"));
    }
    Ok(())
}
