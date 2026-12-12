//! Host faults reach the guest through a signal handler. Manager requests
//! stay blocked on every host thread and wake the guest through a signalfd.
//! Applications never raise host signals; their exceptions arrive through the
//! switcher.
//!
//! Signal frames are built on the interrupted stack (no alternate stack), so a
//! guest fault handler may sleep and its guest task may later resume on
//! another host thread.
use crate::kernel::Kernel;
use gflux_abi::linux::signal;
use std::ffi::c_void;
use std::io;
use std::os::fd::{FromRawFd, OwnedFd};
use std::ptr;
use std::sync::atomic::{AtomicPtr, Ordering};

/// Keeps the calling host thread's signals bound until they are blocked again.
pub struct BoundSignalHostThread<'a> {
    actions: &'a Actions<'a>,
    _thread: std::marker::PhantomData<std::rc::Rc<()>>,
}

impl Drop for BoundSignalHostThread<'_> {
    fn drop(&mut self) {
        if self.actions.block_current().is_err() {
            unsafe { libc::_exit(1) }
        }
    }
}

static DISPATCH: AtomicPtr<Kernel> = AtomicPtr::new(ptr::null_mut());

const SIGNALS: [i32; 7] = [
    libc::SIGSEGV,
    libc::SIGBUS,
    libc::SIGILL,
    libc::SIGFPE,
    libc::SIGTRAP,
    libc::SIGSYS,
    libc::SIGUSR2,
];

pub struct Actions<'a> {
    pub control: OwnedFd,
    saved: Vec<(i32, libc::sigaction)>,
    set: libc::sigset_t,
    old_mask: libc::sigset_t,
    _kernel: &'a Kernel,
}
unsafe impl Sync for Actions<'_> {}

impl<'a> Actions<'a> {
    /// # Safety
    /// One instance owns process signals. Its kernel and this guard outlive
    /// every registered host thread, all of which must join before this guard
    /// is dropped.
    pub unsafe fn install(kernel: &'a Kernel) -> io::Result<Self> {
        // SAFETY: the initialized set has only the process-directed control signal.
        let mut control_set = unsafe { std::mem::zeroed() };
        let fd = unsafe {
            libc::sigemptyset(&mut control_set);
            libc::sigaddset(&mut control_set, signal::SIGNAL_DOORBELL);
            libc::signalfd(-1, &control_set, libc::SFD_NONBLOCK | libc::SFD_CLOEXEC)
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: signalfd created a new descriptor owned by this instance.
        let control = unsafe { OwnedFd::from_raw_fd(fd) };
        DISPATCH
            .compare_exchange(
                ptr::null_mut(),
                ptr::from_ref(kernel).cast_mut(),
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| {
                io::Error::new(
                    io::ErrorKind::AlreadyExists,
                    "signal instance already active",
                )
            })?;
        let mut guard = Self {
            control,
            saved: Vec::new(),
            set: control_set,
            old_mask: unsafe { std::mem::zeroed() },
            _kernel: kernel,
        };
        for signal in SIGNALS {
            // SIGSYS stays deliverable so seccomp failures remain visible.
            if signal != libc::SIGSYS {
                unsafe { libc::sigaddset(&mut guard.set, signal) };
            }
        }
        mask(libc::SIG_BLOCK, &guard.set, &mut guard.old_mask)?;
        // Host threads inherit the blocked mask. Their unblock set excludes control.
        unsafe { libc::sigdelset(&mut guard.set, signal::SIGNAL_DOORBELL) };
        for signal in SIGNALS {
            let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
            action.sa_sigaction = entry_address();
            action.sa_flags = libc::SA_SIGINFO;
            // A fault handler may fault again while resolving the first one.
            if signal == libc::SIGSEGV || signal == libc::SIGBUS {
                action.sa_flags |= libc::SA_NODEFER;
            }
            unsafe {
                libc::sigfillset(&mut action.sa_mask);
                libc::sigdelset(&mut action.sa_mask, signal);
                libc::sigdelset(&mut action.sa_mask, libc::SIGSEGV);
                libc::sigdelset(&mut action.sa_mask, libc::SIGBUS);
            }
            let mut saved = unsafe { std::mem::zeroed() };
            if unsafe { libc::sigaction(signal, &action, &mut saved) } != 0 {
                return Err(io::Error::last_os_error());
            }
            guard.saved.push((signal, saved));
        }
        Ok(guard)
    }

    /// Keep the calling host thread's signals bound until the guard drops.
    pub fn bind_host_thread(&self) -> BoundSignalHostThread<'_> {
        BoundSignalHostThread {
            actions: self,
            _thread: std::marker::PhantomData,
        }
    }

    pub fn block_current(&self) -> io::Result<()> {
        mask(libc::SIG_BLOCK, &self.set, ptr::null_mut())
    }

    pub fn unblock_current(&self) -> io::Result<()> {
        mask(libc::SIG_UNBLOCK, &self.set, ptr::null_mut())
    }
}

impl Drop for Actions<'_> {
    fn drop(&mut self) {
        for (signal, saved) in self.saved.iter().rev() {
            if unsafe { libc::sigaction(*signal, saved, ptr::null_mut()) } != 0 {
                unsafe { libc::_exit(1) };
            }
        }
        DISPATCH.store(ptr::null_mut(), Ordering::Release);
        let _ = mask(libc::SIG_SETMASK, &self.old_mask, ptr::null_mut());
    }
}

fn mask(operation: i32, set: &libc::sigset_t, old: *mut libc::sigset_t) -> io::Result<()> {
    let result = unsafe { libc::pthread_sigmask(operation, set, old) };
    if result != 0 {
        return Err(io::Error::from_raw_os_error(result));
    }
    Ok(())
}

fn entry_address() -> usize {
    dispatch as *const () as usize
}

/// Terminate the host process as the signal that made the guest fail.
///
/// Restoring the default disposition and raising the signal again
/// preserves the parent process's signal status and leaves core-dump policy
/// intact. The fallback is only used when the signal operations themselves
/// fail.
fn exit_by_signal(signal: i32) -> ! {
    // SAFETY: The helper runs only from the registered signal handler. All
    // state passed to libc is stack-local and the operations do not borrow
    // Rust-managed data across the signal boundary.
    unsafe {
        let mut action: libc::sigaction = std::mem::zeroed();
        action.sa_sigaction = libc::SIG_DFL;
        if libc::sigemptyset(&mut action.sa_mask) != 0
            || libc::sigaction(signal, &action, ptr::null_mut()) != 0
        {
            libc::_exit(128 + signal);
        }

        let mut set: libc::sigset_t = std::mem::zeroed();
        if libc::sigemptyset(&mut set) != 0
            || libc::sigaddset(&mut set, signal) != 0
            || libc::sigprocmask(libc::SIG_UNBLOCK, &set, ptr::null_mut()) != 0
            || libc::raise(signal) != 0
        {
            libc::_exit(128 + signal);
        }
        libc::_exit(128 + signal);
    }
}

/// Runs with whatever FS base the interrupted code had loaded: the guest
/// kernel keeps the application's TLS in FS, so this handler must not use
/// thread-local storage or anything in glibc that does. It reads only statics
/// and enters the guest, which finds its CPU through GS.
unsafe extern "C" fn dispatch(signal: i32, info: *mut libc::siginfo_t, frame: *mut c_void) {
    let Some(target) = (unsafe { DISPATCH.load(Ordering::Acquire).as_ref() }) else {
        exit_by_signal(signal)
    };
    if unsafe { target.signal(signal, info.cast(), frame) } < 0 {
        exit_by_signal(signal)
    }
}
