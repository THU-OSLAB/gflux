//! Application signal forwarding and exit reaping for the trusted init.
use crate::syscall::check;
use rustix::io::Errno;
use rustix::process::{Pid, Signal, WaitOptions, kill_process_group, waitpid};
use std::io;
use std::sync::atomic::{AtomicI32, Ordering};

static CHILD: AtomicI32 = AtomicI32::new(0);

extern "C" fn forward(signal: i32) {
    let child = CHILD.load(Ordering::Relaxed);
    if child > 0 {
        let Some(pid) = Pid::from_raw(child) else {
            return;
        };
        // SAFETY: installed handlers receive only forwarded nonzero signal
        // numbers in the kernel range, which this process's libc does not use.
        let signal = unsafe { Signal::from_raw_unchecked(signal) };
        let _ = kill_process_group(pid, signal);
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
        // SAFETY: libc::sigaction is a plain C struct with no invalid bit pattern.
        let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
        action.sa_sigaction = forward as *const () as usize;
        action.sa_flags = libc::SA_RESTART;
        // SAFETY: action holds the live forwarding handler pointer and flags.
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
    let Some(pid) = Pid::from_raw(child) else {
        return Err(io::Error::other("invalid child process"));
    };
    loop {
        match waitpid(Some(pid), WaitOptions::empty()) {
            Ok(Some((_, status))) => return Ok(status.as_raw()),
            Ok(None) => continue,
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
}

/// Signal the application's process group; an already-empty group is not an error.
pub fn signal(child: i32, value: u8) -> io::Result<()> {
    if !(1..=64).contains(&value) {
        return Err(io::Error::other("invalid application signal"));
    }
    let Some(pid) = Pid::from_raw(child) else {
        return Err(io::Error::other("invalid application process"));
    };
    // SAFETY: value was checked to be in 1..=64, a valid nonzero Linux signal.
    let signal = unsafe { Signal::from_raw_unchecked(value.into()) };
    match kill_process_group(pid, signal) {
        Ok(()) | Err(Errno::SRCH) => Ok(()),
        Err(error) => Err(error.into()),
    }
}
