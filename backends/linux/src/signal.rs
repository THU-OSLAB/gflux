//! Signal actions are process-wide; stacks and native registrations are CPU
//! owned. The instance retains this guard until every CPU and sender joins.
use crate::{
    kernel::Kernel,
    memory::{Mapping, PAGE_SIZE},
};
use gflux_abi::native;
use std::ffi::c_void;
use std::io;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicPtr, Ordering};

struct Dispatch {
    ready: AtomicBool,
    kernel: *const Kernel,
    cpus: usize,
    features: u32,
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
        let target = Box::new(Dispatch {
            ready: AtomicBool::new(false),
            kernel,
            cpus,
            features: kernel.description().features,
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
            gflux_abi::linux::SIGNAL_DOORBELL,
        ];
        for signal in extra {
            if *signal <= 0 || *signal >= 65 || [libc::SIGKILL, libc::SIGSTOP].contains(signal) {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidInput,
                    "invalid native bridge signal",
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
            action.sa_sigaction = entry_address(guard.target.features & native::MPK != 0);
            action.sa_flags = libc::SA_SIGINFO | libc::SA_ONSTACK;
            if signal == libc::SIGSEGV || signal == libc::SIGBUS {
                action.sa_flags |= libc::SA_NODEFER;
            }
            unsafe {
                libc::sigfillset(&mut action.sa_mask);
                libc::sigdelset(&mut action.sa_mask, signal);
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
            .checked_mul(native::SIGNAL_SLOTS + 1)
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
            ss_size: if cfg!(target_arch = "x86_64") {
                slot_bytes
            } else {
                arena_bytes
            },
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
            self.slot_bytes * (native::SIGNAL_SLOTS + 1),
        )
    }
}
impl Drop for SignalStack {
    fn drop(&mut self) {
        if unsafe { libc::sigaltstack(&self.original, ptr::null_mut()) } != 0 {
            // An active native frame must never be left pointing into freed
            // storage. This is the isolated worker, so fail the whole instance.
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

#[cfg(target_arch = "x86_64")]
core::arch::global_asm!(include_str!("arch/x86/signal.S"), options(att_syntax));
#[cfg(target_arch = "riscv64")]
core::arch::global_asm!(include_str!("arch/riscv/signal.S"));
unsafe extern "C" {
    fn gflux_signal_protected();
    fn gflux_signal_trusted();
}
pub(crate) fn entry_address(protected: bool) -> usize {
    if protected {
        gflux_signal_protected as *const () as usize
    } else {
        gflux_signal_trusted as *const () as usize
    }
}

#[cfg(target_arch = "x86_64")]
#[unsafe(no_mangle)]
unsafe extern "C" fn gflux_dispatch_host_signal(
    signal: i32,
    info: *mut c_void,
    frame: *mut c_void,
    rights: u32,
    cookie: u64,
    _host_tls: usize,
) {
    let Some(target) = (unsafe { DISPATCH.load(Ordering::Acquire).as_ref() }) else {
        unsafe {
            libc::_exit(128 + signal);
        }
    };
    if signal == gflux_abi::linux::SIGNAL_DOORBELL && !target.ready.load(Ordering::Acquire) {
        // A stop request during bootstrap aborts the isolated process before
        // a kernel task exists to receive it.
        unsafe {
            libc::_exit(128 + signal);
        }
    }
    let logical = (cookie & native::SIGNAL_COOKIE_CPU) as usize;
    let valid = cookie & native::SIGNAL_COOKIE_VALID != 0 && logical < target.cpus;
    let cpu = if valid { logical as i32 } else { -1 };
    let enabled = i32::from(valid && cookie & native::SIGNAL_COOKIE_ENABLED != 0);
    let result = unsafe { (*target.kernel).signal(signal, info, frame, rights, cpu, enabled) };
    if result < 0 {
        unsafe {
            libc::_exit(128 + signal);
        }
    }
}

#[cfg(target_arch = "riscv64")]
#[unsafe(no_mangle)]
unsafe extern "C" fn gflux_dispatch_host_signal(
    signal: i32,
    info: *mut c_void,
    frame: *mut c_void,
    status: u64,
) -> i32 {
    let Some(target) = (unsafe { DISPATCH.load(Ordering::Acquire).as_ref() }) else {
        unsafe {
            libc::_exit(128 + signal);
        }
    };
    let flags = frame.cast::<u64>();
    let saved = unsafe { flags.read() };
    if signal == gflux_abi::linux::SIGNAL_DOORBELL && !target.ready.load(Ordering::Acquire) {
        // A stop request during bootstrap aborts the isolated process before
        // a kernel task exists to receive it.
        unsafe {
            libc::_exit(128 + signal);
        }
    }
    let protected = target.features & native::MPK != 0;
    let gate: *const native::RiscvGate;
    unsafe {
        core::arch::asm!("csrr {}, 0x040", out(reg) gate, options(nostack));
    }
    let gate = unsafe { &*gate };
    if gate.cpu >= target.cpus as u64 {
        unsafe {
            libc::_exit(128 + signal);
        }
    }
    let cookie = if protected {
        saved
    } else {
        0x4d50_0000_0000_0000
            | u64::from(saved & (1 << 48) != 0)
            | (u64::from(gate.phase == 1) << 1)
            | (u64::from(status & 0x100 != 0) << 2)
    };
    if !protected {
        unsafe {
            flags.write(cookie);
        }
    }
    let result = unsafe {
        (*target.kernel).signal(signal, info, frame, 0, gate.cpu as i32, (cookie & 1) as i32)
    };
    if !protected {
        unsafe {
            flags.write(if result == 2 {
                saved & !(1 << 48)
            } else {
                saved
            });
        }
    }
    result
}
