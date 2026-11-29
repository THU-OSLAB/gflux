//! Host signals that reach the guest kernel: synchronous faults raised by guest
//! kernel code (for example user-copy faults on a not yet mapped page) and
//! control signals from the runtime. Applications never raise host signals;
//! their exceptions arrive through the switcher.
//!
//! Signal frames are built on the interrupted stack (no alternate stack), so a
//! guest fault handler may sleep and its guest task may later resume on
//! another host thread.
use crate::kernel::Kernel;
use gflux_abi::linux::signal;
use std::cell::Cell;
use std::ffi::c_void;
use std::io;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicPtr, Ordering};

struct Dispatch {
    ready: AtomicBool,
    kernel: *const Kernel,
}

thread_local! {
    /// Guest CPU served by this host thread; set before its signals unblock.
    static GUEST_CPU: Cell<i32> = const { Cell::new(-1) };
}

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
        GUEST_CPU.set(-1);
    }
}

static DISPATCH: AtomicPtr<Dispatch> = AtomicPtr::new(ptr::null_mut());

const SIGNALS: [i32; 8] = [
    libc::SIGSEGV,
    libc::SIGBUS,
    libc::SIGILL,
    libc::SIGFPE,
    libc::SIGTRAP,
    libc::SIGSYS,
    libc::SIGUSR2,
    signal::SIGNAL_DOORBELL,
];

pub struct Actions<'a> {
    target: Box<Dispatch>,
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
        let mut guard = Self {
            target: Box::new(Dispatch {
                ready: AtomicBool::new(false),
                kernel,
            }),
            saved: Vec::new(),
            set: unsafe { std::mem::zeroed() },
            old_mask: unsafe { std::mem::zeroed() },
            _kernel: kernel,
        };
        DISPATCH
            .compare_exchange(
                ptr::null_mut(),
                &mut *guard.target,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .map_err(|_| {
                io::Error::new(
                    io::ErrorKind::AlreadyExists,
                    "signal instance already active",
                )
            })?;
        unsafe { libc::sigemptyset(&mut guard.set) };
        for signal in SIGNALS {
            // SIGSYS stays deliverable so seccomp failures remain visible.
            if signal != libc::SIGSYS {
                unsafe { libc::sigaddset(&mut guard.set, signal) };
            }
        }
        mask(libc::SIG_BLOCK, &guard.set, &mut guard.old_mask)?;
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

    /// Bind the calling host thread to its guest CPU before unblocking signals.
    pub fn bind_host_thread(&self, logical: usize) -> BoundSignalHostThread<'_> {
        GUEST_CPU.set(logical as i32);
        BoundSignalHostThread {
            actions: self,
            _thread: std::marker::PhantomData,
        }
    }

    pub fn mark_ready(&self) {
        self.target.ready.store(true, Ordering::Release);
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

/// The guest kernel always runs with the host thread's TLS, so the handler
/// can use thread-local storage directly.
unsafe extern "C" fn dispatch(signal: i32, info: *mut libc::siginfo_t, frame: *mut c_void) {
    let Some(target) = (unsafe { DISPATCH.load(Ordering::Acquire).as_ref() }) else {
        unsafe { libc::_exit(128 + signal) }
    };
    // A stop request during bootstrap ends the process before a guest task
    // exists to receive it.
    if signal == signal::SIGNAL_DOORBELL && !target.ready.load(Ordering::Acquire) {
        unsafe { libc::_exit(128 + signal) }
    }
    let cpu = GUEST_CPU.get();
    if unsafe { (*target.kernel).signal(signal, info.cast(), frame, cpu) } < 0 {
        unsafe { libc::_exit(128 + signal) }
    }
}
