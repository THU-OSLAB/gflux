//! Application signal forwarding and exit reaping for the trusted init.
use crate::syscall::check;
use std::io;
use std::sync::atomic::{AtomicI32, Ordering};

static CHILD: AtomicI32 = AtomicI32::new(0);

extern "C" fn forward(signal: i32) {
    let child = CHILD.load(Ordering::Relaxed);
    if child > 0 {
        unsafe {
            libc::kill(-child, signal);
        }
    }
}

/// True for a signal the runtime may send the workload through init: every
/// catchable signal except those init keeps for itself (child exits, broken
/// pipes and synchronous faults) and the real-time signals glibc reserves.
fn forwarded(signal: i32) -> bool {
    !matches!(
        signal,
        libc::SIGKILL
            | libc::SIGSTOP
            | libc::SIGCHLD
            | libc::SIGPIPE
            | libc::SIGSEGV
            | libc::SIGBUS
            | libc::SIGILL
            | libc::SIGFPE
            | libc::SIGTRAP
            | libc::SIGSYS
    ) && !(32..libc::SIGRTMIN()).contains(&signal)
}

/// Install the manager-to-workload signal path; Linux owns job control itself.
pub fn install(child: i32, mode: crate::host::Host) -> io::Result<()> {
    if mode != crate::host::Host::Linux {
        return Ok(());
    }
    CHILD.store(child, Ordering::Relaxed);
    for signal in (1..=libc::SIGRTMAX()).filter(|&signal| forwarded(signal)) {
        let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
        action.sa_sigaction = forward as *const () as usize;
        action.sa_flags = libc::SA_RESTART;
        check(
            unsafe { libc::sigaction(signal, &action, std::ptr::null_mut()) } as _,
            "init signal forwarding",
        )?;
    }
    Ok(())
}

pub fn release(child: i32) {
    if child == CHILD.load(Ordering::Relaxed) {
        CHILD.store(0, Ordering::Relaxed);
    }
}

pub fn reap(child: i32) -> io::Result<i32> {
    let mut status = 0;
    loop {
        if unsafe { libc::waitpid(child, &mut status, 0) } == child {
            return Ok(status);
        }
        if io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
            return Err(io::Error::last_os_error());
        }
    }
}

/// Signal the application's process group; an already-empty group is not an error.
pub fn signal(child: i32, value: u8) -> io::Result<()> {
    if !(1..=64).contains(&value) {
        return Err(io::Error::other("invalid application signal"));
    }
    if unsafe { libc::kill(-child, value as _) } != 0
        && io::Error::last_os_error().raw_os_error() != Some(libc::ESRCH)
    {
        return Err(io::Error::last_os_error());
    }
    Ok(())
}
