//! Host faults reach the guest through a signal handler; manager requests wake the
//! guest through a signalfd. Signal frames are built on the interrupted stack (no
//! alternate stack), so a guest fault handler may sleep and its task may resume on
//! another host thread.
use crate::exit_now;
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
            exit_now(1)
        }
    }
}

/// Owned signal set; construction keeps the libc representation initialized.
struct SignalSet(libc::sigset_t);

impl SignalSet {
    fn empty() -> Self {
        // SAFETY: sigemptyset initializes the owned POD set.
        unsafe {
            let mut set: libc::sigset_t = std::mem::zeroed();
            libc::sigemptyset(&mut set);
            Self(set)
        }
    }

    fn full() -> Self {
        // SAFETY: sigfillset initializes the owned POD set.
        unsafe {
            let mut set: libc::sigset_t = std::mem::zeroed();
            libc::sigfillset(&mut set);
            Self(set)
        }
    }

    fn add(&mut self, signal: i32) {
        // SAFETY: self owns an initialized sigset_t; callers pass libc signal constants.
        unsafe { libc::sigaddset(&mut self.0, signal) };
    }

    fn remove(&mut self, signal: i32) {
        // SAFETY: self owns an initialized sigset_t; callers pass libc signal constants.
        unsafe { libc::sigdelset(&mut self.0, signal) };
    }

    fn as_ptr(&self) -> *const libc::sigset_t {
        &self.0
    }

    fn as_mut_ptr(&mut self) -> *mut libc::sigset_t {
        &mut self.0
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
    set: SignalSet,
    old_mask: SignalSet,
    _kernel: &'a Kernel,
}
// SAFETY: Actions and its Kernel outlive all registered threads per install's contract.
unsafe impl Sync for Actions<'_> {}

impl<'a> Actions<'a> {
    /// # Safety
    /// One instance owns process signals; kernel and guard outlive every host
    /// thread, all of which join before drop.
    pub unsafe fn install(kernel: &'a Kernel) -> io::Result<Self> {
        let mut control_set = SignalSet::empty();
        control_set.add(signal::SIGNAL_DOORBELL);
        // SAFETY: control_set is an initialized SignalSet read by signalfd.
        let fd = unsafe {
            libc::signalfd(
                -1,
                control_set.as_ptr(),
                libc::SFD_NONBLOCK | libc::SFD_CLOEXEC,
            )
        };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }
        // SAFETY: fd is the nonnegative new descriptor returned by signalfd.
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
            old_mask: SignalSet::empty(),
            _kernel: kernel,
        };
        for signal in SIGNALS {
            // SIGSYS stays deliverable so seccomp failures remain visible.
            if signal != libc::SIGSYS {
                guard.set.add(signal);
            }
        }
        mask(libc::SIG_BLOCK, &guard.set, Some(&mut guard.old_mask))?;
        // Host threads inherit the blocked mask. Their unblock set excludes control.
        guard.set.remove(signal::SIGNAL_DOORBELL);
        for signal in SIGNALS {
            let mut action_mask = SignalSet::full();
            action_mask.remove(signal);
            action_mask.remove(libc::SIGSEGV);
            action_mask.remove(libc::SIGBUS);
            let mut flags = libc::SA_SIGINFO;
            // A fault handler may fault again while resolving the first one.
            if signal == libc::SIGSEGV || signal == libc::SIGBUS {
                flags |= libc::SA_NODEFER;
            }
            let mut saved = std::mem::MaybeUninit::<libc::sigaction>::uninit();
            // SAFETY: action is zero-initialized and filled before sigaction; saved is output.
            let result = unsafe {
                let mut action: libc::sigaction = std::mem::zeroed();
                action.sa_sigaction = entry_address();
                action.sa_mask = action_mask.0;
                action.sa_flags = flags;
                libc::sigaction(signal, &action, saved.as_mut_ptr())
            };
            if result != 0 {
                return Err(io::Error::last_os_error());
            }
            // SAFETY: sigaction returned 0 above, so saved is initialized.
            let saved = unsafe { saved.assume_init() };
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
        mask(libc::SIG_BLOCK, &self.set, None)
    }

    pub fn unblock_current(&self) -> io::Result<()> {
        mask(libc::SIG_UNBLOCK, &self.set, None)
    }
}

impl Drop for Actions<'_> {
    fn drop(&mut self) {
        for (signal, saved) in self.saved.iter().rev() {
            // SAFETY: saved came from a successful sigaction installing this guard's handler.
            if unsafe { libc::sigaction(*signal, saved, ptr::null_mut()) } != 0 {
                exit_now(1);
            }
        }
        DISPATCH.store(ptr::null_mut(), Ordering::Release);
        let _ = mask(libc::SIG_SETMASK, &self.old_mask, None);
    }
}

fn mask(operation: i32, set: &SignalSet, old: Option<&mut SignalSet>) -> io::Result<()> {
    let old = old.map_or(ptr::null_mut(), |set| set.as_mut_ptr());
    // SAFETY: set and old are owned initialized SignalSets valid for the call.
    let result = unsafe { libc::pthread_sigmask(operation, set.as_ptr(), old) };
    if result != 0 {
        return Err(io::Error::from_raw_os_error(result));
    }
    Ok(())
}

fn entry_address() -> usize {
    dispatch as *const () as usize
}

/// Terminate the host process as the signal that made the guest fail, preserving
/// the parent's signal status and core-dump policy; exit_now is the fallback.
fn exit_by_signal(signal: i32) -> ! {
    let action_mask = SignalSet::empty();
    // SAFETY: action is zero-initialized and filled with SIG_DFL and an empty mask.
    if unsafe {
        let mut action: libc::sigaction = std::mem::zeroed();
        action.sa_sigaction = libc::SIG_DFL;
        action.sa_mask = action_mask.0;
        libc::sigaction(signal, &action, ptr::null_mut())
    } != 0
    {
        exit_now(128 + signal);
    }
    let mut set = SignalSet::empty();
    set.add(signal);
    // SAFETY: set owns an initialized sigset_t; old mask is null and SIG_UNBLOCK is valid.
    if unsafe { libc::sigprocmask(libc::SIG_UNBLOCK, set.as_ptr(), ptr::null_mut()) } != 0 {
        exit_now(128 + signal);
    }
    // SAFETY: signal is the caught signal and its disposition is now SIG_DFL.
    unsafe { libc::raise(signal) };
    exit_now(128 + signal);
}

/// Runs with the interrupted FS base (application TLS), so it uses no TLS or glibc state;
/// it reads statics and enters the guest, which finds its CPU through GS.
///
/// # Safety
/// Called only by host signal delivery with the kernel-built siginfo and frame.
unsafe extern "C" fn dispatch(signal: i32, info: *mut libc::siginfo_t, frame: *mut c_void) {
    let kernel_pointer = DISPATCH.load(Ordering::Acquire);
    // SAFETY: DISPATCH points to the active Kernel; frame is writable by contract.
    let result = unsafe {
        let Some(target) = kernel_pointer.as_ref() else {
            exit_by_signal(signal)
        };
        target.signal(signal, info.cast(), frame)
    };
    if result < 0 {
        exit_by_signal(signal)
    }
}
