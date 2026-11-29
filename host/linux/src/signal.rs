//! Signal actions are process-wide; stacks and thread registrations are CPU
//! owned. The instance retains this guard until every CPU and sender joins.
use crate::{
    kernel::Kernel,
    memory::{Mapping, PAGE_SIZE},
};
use gflux_abi::linux::signal;

const COOKIE_VALID: u64 = 1 << 15;
const COOKIE_ENABLED: u64 = 1 << 14;
const COOKIE_CPU: u64 = (1 << 14) - 1;
use std::ffi::c_void;
use std::io;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicPtr, AtomicUsize, Ordering};

struct Dispatch {
    ready: AtomicBool,
    kernel: *const Kernel,
    cpus: usize,
    features: u32,
    host_threads: Box<[SignalHostThread]>,
}

#[derive(Default)]
struct SignalHostThread {
    tid: AtomicI32,
    tls: AtomicUsize,
}

/// Holds one host thread's POSIX signal identity until its signals have been blocked.
pub struct BoundSignalHostThread<'a> {
    actions: &'a Actions<'a>,
    slot: &'a SignalHostThread,
    _thread: std::marker::PhantomData<std::rc::Rc<()>>,
}

impl Drop for BoundSignalHostThread<'_> {
    fn drop(&mut self) {
        if self.actions.block_current().is_err() {
            unsafe { libc::_exit(1) }
        }
        self.slot.tid.store(0, Ordering::Release);
    }
}

static DISPATCH: AtomicPtr<Dispatch> = AtomicPtr::new(ptr::null_mut());

pub struct Actions<'a> {
    target: Box<Dispatch>,
    saved: Vec<(i32, libc::sigaction)>,
    set: libc::sigset_t,
    old_mask: libc::sigset_t,
    mask_ready: bool,
    _kernel: &'a Kernel,
}
unsafe impl Sync for Actions<'_> {}

impl<'a> Actions<'a> {
    /// # Safety
    /// One instance owns process signals. Its kernel and this guard outlive
    /// every registered CPU, callback and timer sender, all of which must join
    /// before this guard is dropped.
    pub unsafe fn install(kernel: &'a Kernel, cpus: usize, extra: &[i32]) -> io::Result<Self> {
        if cpus == 0 || cpus > COOKIE_CPU as usize + 1 {
            return Err(io::Error::other("host thread count exceeds signal ABI"));
        }
        let target = Box::new(Dispatch {
            ready: AtomicBool::new(false),
            kernel,
            cpus,
            features: kernel.description().features,
            host_threads: (0..cpus).map(|_| SignalHostThread::default()).collect(),
        });
        let mut guard = Self {
            target,
            saved: Vec::new(),
            set: unsafe { std::mem::zeroed() },
            old_mask: unsafe { std::mem::zeroed() },
            mask_ready: false,
            _kernel: kernel,
        };
        let mut signals = vec![
            libc::SIGSEGV,
            libc::SIGBUS,
            libc::SIGILL,
            libc::SIGFPE,
            libc::SIGTRAP,
            libc::SIGSYS,
            libc::SIGUSR2,
            signal::SIGNAL_DOORBELL,
        ];
        signals.push(signal::THREAD_IRQ_SIGNAL);
        for signal in extra {
            if *signal <= 0 || *signal >= 65 || [libc::SIGKILL, libc::SIGSTOP].contains(signal) {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "invalid host bridge signal",
                ));
            }
            if !signals.contains(signal) {
                signals.push(*signal);
            }
        }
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
        unsafe {
            libc::sigemptyset(&mut guard.set);
        }
        for signal in &signals {
            if *signal != libc::SIGSYS {
                unsafe {
                    libc::sigaddset(&mut guard.set, *signal);
                }
            }
        }
        mask(libc::SIG_BLOCK, &guard.set, &mut guard.old_mask)?;
        guard.mask_ready = true;
        for signal in signals {
            let mut action: libc::sigaction = unsafe { std::mem::zeroed() };
            action.sa_sigaction = entry_address();
            action.sa_flags = libc::SA_SIGINFO | libc::SA_ONSTACK;
            if signal == libc::SIGSEGV || signal == libc::SIGBUS {
                action.sa_flags |= libc::SA_NODEFER;
            }
            unsafe {
                libc::sigfillset(&mut action.sa_mask);
                libc::sigdelset(&mut action.sa_mask, signal);
                // An guest timer or IPI callback can touch a lazily projected
                // kernel mapping. Linux must be able to deliver that fault
                // while the asynchronous IRQ signal frame is still live.
                libc::sigdelset(&mut action.sa_mask, libc::SIGSEGV);
                libc::sigdelset(&mut action.sa_mask, libc::SIGBUS);
            }
            let mut saved = unsafe { std::mem::zeroed() };
            if unsafe { libc::sigaction(signal, &action, &mut saved) } != 0 {
                return Err(io::Error::last_os_error());
            }
            guard.saved.push((signal, saved));
            if signal != libc::SIGSYS {
                unsafe {
                    libc::sigaddset(&mut guard.set, signal);
                }
            }
        }
        Ok(guard)
    }

    /// Bind the calling thread and its host TLS before unblocking POSIX signals.
    pub fn bind_host_thread(&self, logical: usize) -> io::Result<BoundSignalHostThread<'_>> {
        let slot = self
            .target
            .host_threads
            .get(logical)
            .ok_or_else(|| io::Error::other("invalid logical CPU"))?;
        let tls = crate::arch::x86::tls();
        if tls == 0 {
            return Err(io::Error::other("host thread has no host TLS"));
        }
        let tid = unsafe { libc::syscall(libc::SYS_gettid) } as i32;
        if self
            .target
            .host_threads
            .iter()
            .any(|w| w.tid.load(Ordering::Acquire) == tid)
            || slot
                .tid
                .compare_exchange(0, -1, Ordering::AcqRel, Ordering::Acquire)
                .is_err()
        {
            return Err(io::Error::other(
                "host thread signal identity already bound",
            ));
        }
        slot.tls.store(tls, Ordering::Relaxed);
        slot.tid.store(tid, Ordering::Release);
        Ok(BoundSignalHostThread {
            actions: self,
            slot,
            _thread: std::marker::PhantomData,
        })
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
                unsafe {
                    libc::_exit(1);
                }
            }
        }
        let _ = DISPATCH.compare_exchange(
            &mut *self.target,
            ptr::null_mut(),
            Ordering::AcqRel,
            Ordering::Acquire,
        );
        if self.mask_ready {
            let _ = mask(libc::SIG_SETMASK, &self.old_mask, ptr::null_mut());
        }
    }
}

pub struct SignalStack {
    mapping: Mapping,
    original: libc::stack_t,
    slot_bytes: usize,
}

impl SignalStack {
    pub fn install() -> io::Result<Self> {
        // Match glibc's dynamic SIGSTKSZ without embedding its private
        // sysconf enumeration: max(SIGSTKSZ, max(MINSIGSTKSZ, auxv) * 4).
        let minimum =
            (unsafe { libc::getauxval(libc::AT_MINSIGSTKSZ) } as usize).max(libc::MINSIGSTKSZ);
        let dynamic = minimum
            .checked_mul(4)
            .ok_or_else(|| io::Error::other("signal stack size overflow"))?;
        let slot_bytes = libc::SIGSTKSZ
            .max(dynamic)
            .checked_add(PAGE_SIZE - 1)
            .map(|size| size & !(PAGE_SIZE - 1))
            .ok_or_else(|| io::Error::other("signal stack size overflow"))?;
        let arena_bytes = slot_bytes
            .checked_mul(signal::STACK_SLOTS + 1)
            .ok_or_else(|| io::Error::other("signal arena size overflow"))?;
        let mapping = Mapping::stack(
            arena_bytes
                .checked_add(2 * PAGE_SIZE)
                .ok_or_else(|| io::Error::other("signal mapping size overflow"))?,
        )?;
        unsafe {
            mapping.protect(libc::PROT_NONE)?;
        }
        if unsafe {
            libc::mprotect(
                (mapping.address() + PAGE_SIZE) as *mut c_void,
                arena_bytes,
                libc::PROT_READ | libc::PROT_WRITE,
            )
        } != 0
        {
            return Err(io::Error::last_os_error());
        }
        let mut original = unsafe { std::mem::zeroed() };
        let stack = libc::stack_t {
            ss_sp: (mapping.address() + PAGE_SIZE) as *mut c_void,
            ss_size: slot_bytes,
            ss_flags: 0,
        };
        if unsafe { libc::sigaltstack(&stack, &mut original) } != 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Self {
            mapping,
            original,
            slot_bytes,
        })
    }

    pub fn address(&self) -> usize {
        self.mapping.address() + PAGE_SIZE + self.slot_bytes
    }
    pub fn slot_bytes(&self) -> usize {
        self.slot_bytes
    }
    pub fn arena(&self) -> (usize, usize) {
        (
            self.mapping.address() + PAGE_SIZE,
            self.slot_bytes * (signal::STACK_SLOTS + 1),
        )
    }
}
impl Drop for SignalStack {
    fn drop(&mut self) {
        if unsafe { libc::sigaltstack(&self.original, ptr::null_mut()) } != 0 {
            // An active host signal frame must never be left pointing into freed
            // storage. This is the isolated host process, so fail the whole instance.
            unsafe {
                libc::_exit(1);
            }
        }
    }
}

fn mask(operation: i32, set: &libc::sigset_t, old: *mut libc::sigset_t) -> io::Result<()> {
    let result = unsafe { libc::pthread_sigmask(operation, set, old) };
    if result != 0 {
        return Err(io::Error::from_raw_os_error(result));
    }
    Ok(())
}

unsafe extern "C" {
    fn gflux_signal_posix();
}
fn entry_address() -> usize {
    gflux_signal_posix as *const () as usize
}

#[repr(C)]
struct SignalIdentity {
    tls: usize,
    logical: usize,
}

// Called before host FS is restored. Only inspect immutable storage and atomics.
#[unsafe(no_mangle)]
extern "C" fn gflux_posix_identity(tid: i32) -> SignalIdentity {
    // SAFETY: Actions owns the table until every host thread has joined.
    if let Some(dispatch) = unsafe { DISPATCH.load(Ordering::Acquire).as_ref() } {
        for (logical, host_thread) in dispatch.host_threads.iter().enumerate() {
            if host_thread.tid.load(Ordering::Acquire) == tid {
                return SignalIdentity {
                    tls: host_thread.tls.load(Ordering::Relaxed),
                    logical,
                };
            }
        }
    }
    SignalIdentity { tls: 0, logical: 0 }
}

#[unsafe(no_mangle)]
unsafe extern "C" fn gflux_dispatch_posix_signal(
    signal: i32,
    info: *mut c_void,
    frame: *mut c_void,
    logical: usize,
) {
    // SAFETY: Linux supplies the interrupted mask in the SA_SIGINFO ucontext.
    let interrupted = unsafe { &(*frame.cast::<libc::ucontext_t>()).uc_sigmask };
    let enabled = unsafe {
        libc::sigismember(interrupted, signal::THREAD_IRQ_SIGNAL) == 0
            && libc::sigismember(interrupted, crate::timer::SIGNAL) == 0
    };
    let mut cookie = COOKIE_VALID | logical as u64;
    if enabled {
        cookie |= COOKIE_ENABLED;
    }
    unsafe { gflux_dispatch_host_signal(signal, info, frame, cookie, 0) };
}

#[cfg(target_arch = "x86_64")]
#[unsafe(no_mangle)]
unsafe extern "C" fn gflux_dispatch_host_signal(
    signal: i32,
    info: *mut c_void,
    frame: *mut c_void,
    cookie: u64,
    _host_tls: usize,
) {
    let Some(target) = (unsafe { DISPATCH.load(Ordering::Acquire).as_ref() }) else {
        unsafe {
            libc::_exit(128 + signal);
        }
    };
    if signal == signal::SIGNAL_DOORBELL && !target.ready.load(Ordering::Acquire) {
        // A stop request during bootstrap aborts the isolated process before
        // a kernel task exists to receive it.
        unsafe {
            libc::_exit(128 + signal);
        }
    }
    let logical = (cookie & COOKIE_CPU) as usize;
    let valid = cookie & COOKIE_VALID != 0 && logical < target.cpus;
    let mut event = signal;
    if signal == signal::THREAD_IRQ_SIGNAL {
        if !valid {
            unsafe { libc::_exit(128 + signal) }
        }
        event = signal::EVENT_THREAD_IRQ;
    }
    if signal == crate::timer::SIGNAL && !info.is_null() {
        let si = unsafe { &*info.cast::<libc::siginfo_t>() };
        if si.si_code == libc::SI_TIMER {
            if !valid || unsafe { si.si_value().sival_ptr as usize } != logical {
                return;
            }
            if !crate::runtime::timer_expired(logical) {
                return;
            }
            event = signal::EVENT_TIMER;
        }
    }
    let cpu = if valid { logical as i32 } else { -1 };
    let result = unsafe { (*target.kernel).signal(event, info, frame, cpu) };
    if result < 0 {
        unsafe {
            libc::_exit(128 + signal);
        }
    }
}
