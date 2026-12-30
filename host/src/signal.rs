//! Host faults reach the guest through a signal handler; manager requests wake the
//! guest through a signalfd. Signal frames are built on the interrupted stack (no
//! alternate stack), so a guest fault handler may sleep and its task may resume on
//! another host thread.
use crate::exit_now;
use crate::kernel::Kernel;
use gflux_abi::signal;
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
        // SAFETY: `self.0` was initialized by `sigemptyset`/`sigfillset`.
        unsafe { libc::sigaddset(&mut self.0, signal) };
    }

    fn remove(&mut self, signal: i32) {
        // SAFETY: `self.0` was initialized by `sigemptyset`/`sigfillset`.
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

const SIGNALS: [i32; 6] = [
    libc::SIGSEGV,
    libc::SIGBUS,
    libc::SIGILL,
    libc::SIGFPE,
    libc::SIGTRAP,
    libc::SIGSYS,
];

pub struct Actions<'a> {
    pub control: OwnedFd,
    saved: Vec<(i32, libc::sigaction)>,
    set: SignalSet,
    old_mask: Option<SignalSet>,
    _kernel: &'a Kernel,
}
// SAFETY: `Actions` is immutable after `install()`; host threads only read `control`
// and `set` via `pthread_sigmask` until all threads join before `Drop`.
unsafe impl Sync for Actions<'_> {}

impl<'a> Actions<'a> {
    /// # Safety
    /// One instance owns process signals; kernel and guard outlive every host
    /// thread, all of which join before drop.
    pub unsafe fn install(kernel: &'a Kernel) -> io::Result<Self> {
        let mut control_set = SignalSet::empty();
        control_set.add(signal::SIGNAL_DOORBELL);
        // SAFETY: `control_set` is an initialized sigset_t; `-1` requests a new signalfd.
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
            old_mask: None,
            _kernel: kernel,
        };
        for signal in SIGNALS {
            // SIGSYS stays deliverable so seccomp failures remain visible.
            if signal != libc::SIGSYS {
                guard.set.add(signal);
            }
        }
        let mut old_mask = SignalSet::empty();
        mask(libc::SIG_BLOCK, &guard.set, Some(&mut old_mask))?;
        guard.old_mask = Some(old_mask);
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
            // SAFETY: `action` is a fully initialized `sigaction` with `dispatch` as handler.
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
            // SAFETY: `sigaction` succeeded and populated `saved`.
            let saved = unsafe { saved.assume_init() };
            guard.saved.push((signal, saved));
        }
        Ok(guard)
    }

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
            // SAFETY: `saved` holds the prior kernel sigaction saved during `install`.
            if unsafe { libc::sigaction(*signal, saved, ptr::null_mut()) } != 0 {
                exit_now(1);
            }
        }
        DISPATCH.store(ptr::null_mut(), Ordering::Release);
        if let Some(old_mask) = &self.old_mask {
            let _ = mask(libc::SIG_SETMASK, old_mask, None);
        }
    }
}

fn mask(operation: i32, set: &SignalSet, old: Option<&mut SignalSet>) -> io::Result<()> {
    let old = old.map_or(ptr::null_mut(), |set| set.as_mut_ptr());
    // SAFETY: `set` and optional `old` point to valid initialized `sigset_t` values.
    let result = unsafe { libc::pthread_sigmask(operation, set.as_ptr(), old) };
    if result != 0 {
        return Err(io::Error::from_raw_os_error(result));
    }
    Ok(())
}

fn entry_address() -> usize {
    dispatch as *const () as usize
}

/// Linux x86-64 kernel `struct sigaction` for `SYS_rt_sigaction`.
#[repr(C)]
struct KernelSigAction {
    handler: usize,
    flags: u64,
    restorer: usize,
    mask: u64,
}

#[inline(always)]
unsafe fn raw_syscall0(nr: libc::c_long) -> isize {
    let ret: isize;
    // SAFETY: caller selects a 0-argument Linux syscall safe in this context.
    unsafe {
        core::arch::asm!(
            "syscall",
            inlateout("rax") nr as isize => ret,
            out("rcx") _,
            out("r11") _,
            options(nostack),
        );
    }
    ret
}

#[inline(always)]
unsafe fn raw_syscall3(nr: libc::c_long, a1: usize, a2: usize, a3: usize) -> isize {
    let ret: isize;
    // SAFETY: caller selects a 3-argument Linux syscall with valid arguments.
    unsafe {
        core::arch::asm!(
            "syscall",
            inlateout("rax") nr as isize => ret,
            in("rdi") a1,
            in("rsi") a2,
            in("rdx") a3,
            out("rcx") _,
            out("r11") _,
            options(nostack),
        );
    }
    ret
}

#[inline(always)]
unsafe fn raw_syscall4(nr: libc::c_long, a1: usize, a2: usize, a3: usize, a4: usize) -> isize {
    let ret: isize;
    // SAFETY: caller selects a 4-argument Linux syscall with valid arguments.
    unsafe {
        core::arch::asm!(
            "syscall",
            inlateout("rax") nr as isize => ret,
            in("rdi") a1,
            in("rsi") a2,
            in("rdx") a3,
            in("r10") a4,
            out("rcx") _,
            out("r11") _,
            options(nostack),
        );
    }
    ret
}

fn raw_exit_group(code: i32) -> ! {
    // SAFETY: `SYS_exit_group` terminates the process immediately without touching TLS.
    unsafe {
        core::arch::asm!(
            "syscall",
            in("rax") libc::SYS_exit_group,
            in("rdi") code as usize,
            options(nostack, noreturn),
        );
    }
}

/// Terminate the host process as the signal that made the guest fail, preserving
/// the parent's signal status and core-dump policy; raw `exit_group` is the
/// fallback. Uses direct syscalls because the caller runs on the application FS
/// base and cannot touch glibc TLS or `errno`.
fn exit_by_signal(signal: i32) -> ! {
    let fallback = 128_i32.wrapping_add(signal);
    if !(1..=64).contains(&signal) {
        raw_exit_group(fallback);
    }
    let action = KernelSigAction {
        handler: libc::SIG_DFL,
        flags: 0,
        restorer: 0,
        mask: 0,
    };
    let sigset_bytes = size_of::<u64>();
    // SAFETY: `action` matches Linux x86-64 `struct sigaction` and `sigset_bytes == 8`.
    let rc = unsafe {
        raw_syscall4(
            libc::SYS_rt_sigaction,
            signal as usize,
            ptr::from_ref(&action) as usize,
            0,
            sigset_bytes,
        )
    };
    if rc < 0 {
        raw_exit_group(fallback);
    }
    let unblock: u64 = 1u64 << (signal as u32 - 1);
    // SAFETY: `unblock` points to an 8-byte kernel sigset bitmask.
    let rc = unsafe {
        raw_syscall4(
            libc::SYS_rt_sigprocmask,
            libc::SIG_UNBLOCK as usize,
            ptr::from_ref(&unblock) as usize,
            0,
            sigset_bytes,
        )
    };
    if rc < 0 {
        raw_exit_group(fallback);
    }
    // SAFETY: `getpid` and `gettid` take no arguments and never touch TLS.
    let pid = unsafe { raw_syscall0(libc::SYS_getpid) };
    let tid = unsafe { raw_syscall0(libc::SYS_gettid) };
    if pid > 0 && tid > 0 {
        // SAFETY: `tgkill` re-raises `signal` (now SIG_DFL and unblocked) on this thread.
        unsafe {
            raw_syscall3(
                libc::SYS_tgkill,
                pid as usize,
                tid as usize,
                signal as usize,
            );
        }
    }
    raw_exit_group(fallback);
}

/// Runs with the interrupted FS base (application TLS), so it uses no TLS or glibc state;
/// it reads statics and enters the guest, which finds its CPU through GS.
unsafe extern "C" fn dispatch(signal: i32, info: *mut libc::siginfo_t, frame: *mut c_void) {
    let kernel_pointer = DISPATCH.load(Ordering::Acquire);
    // SAFETY: `DISPATCH` points to the live `Kernel` while `Actions` is installed,
    // and `info`/`frame` come directly from the kernel signal delivery frame.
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
