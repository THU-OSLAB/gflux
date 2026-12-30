//! Application signal forwarding, exit status decoding, and reaping for init.
use crate::syscall::check;
use gflux_abi::signal::{MAX_SIGNAL, is_relayed};
use rustix::io::Errno;
use rustix::process::{Pid, Signal, WaitOptions, kill_process, kill_process_group, waitpid};
use std::io;
use std::sync::atomic::{AtomicI32, Ordering};

static CHILD: AtomicI32 = AtomicI32::new(0);

extern "C" fn forward(signal: i32) {
    let child = CHILD.load(Ordering::Relaxed);
    if child > 0 {
        let Some(pid) = Pid::from_raw(child) else {
            return;
        };
        // SAFETY: the kernel invoked this handler with a valid signal number.
        let signal = unsafe { Signal::from_raw_unchecked(signal) };
        if kill_process_group(pid, signal) == Err(Errno::SRCH) {
            // Before the child calls setsid(), its process group does not exist yet.
            let _ = kill_process(pid, signal);
        }
    }
}

/// Install the manager-to-workload signal forwarding handlers for `child`.
pub fn install(child: i32) -> io::Result<()> {
    CHILD.store(child, Ordering::Relaxed);
    for signal in (1..=MAX_SIGNAL).filter(|&signal| is_relayed(signal)) {
        // SAFETY: `libc::sigaction` is a C POD struct for which all-zero is valid.
        let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
        action.sa_sigaction = forward as *const () as usize;
        action.sa_flags = libc::SA_RESTART;
        // SAFETY: `forward` is an async-signal-safe `extern "C"` handler and `&action` is valid.
        check(
            unsafe { libc::sigaction(signal, &action, std::ptr::null_mut()) } as _,
            "init signal forwarding",
        )?;
    }
    Ok(())
}

/// Clear `child` as the signal-forwarding target once it has been reaped.
pub fn release(child: i32) {
    if child == CHILD.load(Ordering::Relaxed) {
        CHILD.store(0, Ordering::Relaxed);
    }
}

/// Block until `child` exits and return its raw Linux `waitpid` status word.
pub fn reap(child: i32) -> io::Result<i32> {
    let Some(pid) = Pid::from_raw(child) else {
        return Err(io::Error::other("invalid child process"));
    };
    loop {
        match waitpid(Some(pid), WaitOptions::empty()) {
            Ok(Some((_, status))) => return Ok(status.as_raw()),
            Ok(None) => return Err(io::Error::other("waitpid returned without status")),
            Err(Errno::INTR) => continue,
            Err(error) => return Err(error.into()),
        }
    }
}

/// Convert a raw Linux `waitpid` status into an OCI exit code (`128 + signal` on signal death).
pub(crate) fn exit_status_code(raw_status: i32) -> u8 {
    if libc::WIFEXITED(raw_status) {
        libc::WEXITSTATUS(raw_status) as u8
    } else {
        (128 + libc::WTERMSIG(raw_status)) as u8
    }
}

/// Terminate an unreaped workload child (if still alive) and reap it.
pub fn kill_and_reap(child: i32) {
    let Some(pid) = Pid::from_raw(child) else {
        return;
    };
    loop {
        match waitpid(Some(pid), WaitOptions::NOHANG) {
            Ok(Some(_)) | Err(Errno::CHILD) => return,
            Err(Errno::INTR) => continue,
            _ => break,
        }
    }
    let _ = kill_process_group(pid, Signal::KILL);
    let _ = kill_process(pid, Signal::KILL);
    let _ = reap(child);
}
