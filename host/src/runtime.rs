//! One isolated process owns one guest. Each host thread calls the guest
//! entry once and retires before the process releases shared resources.
use crate::exit_now;
use crate::{
    confine, cpu, guest::bootstrap::Program, guest::kernel::Kernel, memory::Mapping, ram,
    seccomp::Filter, signal::Actions,
};
use gflux_abi::{boot::LinuxBoot, guest_image};
use std::ffi::{CString, c_void};
use std::io::{self, Write};
use std::os::fd::{AsRawFd, IntoRawFd, RawFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicPtr, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

/// Environment switch disabling the seccomp syscall filter when set to `0`.
pub const SECCOMP_ENV: &str = "GFLUX_HOST_SECCOMP";
/// Environment switch disabling Landlock filesystem confinement when set to `1`.
pub const FS_UNCONFINED_ENV: &str = "GFLUX_HOST_FS_UNCONFINED";

/// Host-side confinement policy parsed once at process startup.
#[derive(Clone, Copy, Debug)]
pub struct Confinement {
    /// Install the seccomp-bpf syscall allowlist before entering the guest.
    pub seccomp: bool,
    /// Install Landlock filesystem confinement over the exported trees.
    pub filesystem: bool,
}

/// Host threads wait for the syscall filter before entering the guest.
const START_HOLD: i32 = 0;
const START_ENTER: i32 = 1;
const START_ABORT: i32 = 2;

struct HostThread {
    instance: AtomicPtr<c_void>,
    logical: usize,
    physical: usize,
    stack: Mapping,
    error: AtomicI32,
}

struct State<'a> {
    kernel: &'a Kernel,
    signals: &'a Actions<'a>,
    program: Program,
    diagnostics: Option<std::fs::File>,
    device_fd: RawFd,
    host_threads: Box<[HostThread]>,
    bound: AtomicUsize,
    start: AtomicI32,
    failed: AtomicBool,
    retired: AtomicUsize,
    wait_status: AtomicI32,
    ring: Option<crate::ring::Ring>,
    _ram: Mapping,
    command_line: CString,
    interpreter: CString,
}

impl State<'_> {
    fn diagnose(&self, message: &[u8]) {
        if let Some(mut file) = self.diagnostics.as_ref() {
            let _ = file.write_all(message);
        } else {
            let _ = io::stderr().write_all(message);
        }
    }

    fn thread_error(&self, context: &str) -> io::Error {
        for thread in &self.host_threads {
            let code = thread.error.load(Ordering::Acquire);
            if code != 0 {
                let error = io::Error::from_raw_os_error(code);
                return io::Error::new(
                    error.kind(),
                    format!("{context} on CPU {}: {error}", thread.logical),
                );
            }
        }
        invalid(context)
    }
}

fn kernel_command_line(config: &LinuxBoot) -> io::Result<CString> {
    // Keep idle CPUs from holding large free lists outside the buddy
    // allocator, where free page reporting cannot return them to the host.
    let mut line = format!(
        "sysctl.vm.percpu_pagelist_high_fraction=512 {} mem={}",
        config.command_line, config.memory_bytes
    );
    if config.counter_hz != 0 {
        // The x86 early boot ABI represents TSC frequency in whole kHz.
        let khz = u32::try_from(config.counter_hz / 1000)
            .ok()
            .filter(|&value| value != 0)
            .ok_or_else(|| invalid("TSC frequency outside the representable kHz range"))?;
        if line
            .split_ascii_whitespace()
            .any(|word| word.starts_with("tsc_early_khz="))
        {
            return Err(invalid("specify the TSC frequency only once"));
        }
        line.push_str(&format!(" tsc_early_khz={khz}"));
    }
    CString::new(line).map_err(io::Error::other)
}

/// # Safety
/// The kernel is trusted code; call at most once before threads or signal registrations.
///
/// Installs Landlock (when `confinement.filesystem` is true) before spawning
/// host threads, and the seccomp allowlist (when `confinement.seccomp` is true)
/// after all host threads exist and before any enters the guest.
pub unsafe fn run(config: &LinuxBoot, confinement: Confinement) -> io::Result<i32> {
    if config.version != 1
        || config.cpus.is_empty()
        || config.memory_bytes < 32 << 20
        || config.memory_bytes & 4095 != 0
        || config.arguments.is_empty()
    {
        return Err(invalid("invalid Linux boot contract"));
    }
    let command_line = kernel_command_line(config)?;
    // SAFETY: caller guarantees `config.kernel` is a trusted local guest image.
    let kernel = unsafe { Kernel::open(Path::new(&config.kernel)) }?;
    preflight()?;
    if config.cpus.len() > kernel.description().max_cpus as usize {
        return Err(invalid("CPU budget exceeds the guest build"));
    }
    cpu::validate(&config.cpus)?;
    let kernel = Box::new(kernel);
    let ram = ram::map(config.memory_bytes)?;
    // SAFETY: single process-wide installation; `kernel` and `signals` outlive all host threads.
    let signals = Box::new(unsafe { Actions::install(&kernel) }?);
    let mut host_threads = Vec::new();
    for (logical, physical) in config.cpus.iter().map(|&cpu| cpu as usize).enumerate() {
        host_threads.push(HostThread {
            instance: AtomicPtr::new(ptr::null_mut()),
            logical,
            physical,
            stack: Mapping::stack(8 << 20)?,
            error: AtomicI32::new(0),
        });
    }
    let diagnostics = config
        .diagnostics
        .as_ref()
        .map(|path| {
            std::fs::OpenOptions::new()
                .write(true)
                .create_new(true)
                .mode(0o600)
                .open(path)
        })
        .transpose()?;
    let device = std::fs::OpenOptions::new()
        .read(true)
        .write(true)
        .open(gflux_abi::abi::DEVICE_PATH)?;
    // SAFETY: REGISTER_RAM takes the length of the live fixed RAM mapping
    // by value. Registration belongs to setup, before guest code can run.
    if unsafe {
        libc::ioctl(
            device.as_raw_fd(),
            gflux_abi::abi::REGISTER_RAM as libc::c_ulong,
            config.memory_bytes,
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    let mut state = Box::new(State {
        device_fd: device.as_raw_fd(),
        kernel: &kernel,
        signals: &signals,
        program: Program::prepare(config)?,
        diagnostics,
        host_threads: host_threads.into_boxed_slice(),
        bound: AtomicUsize::new(0),
        start: AtomicI32::new(START_HOLD),
        failed: AtomicBool::new(false),
        retired: AtomicUsize::new(0),
        wait_status: AtomicI32::new(-1),
        ring: None,
        _ram: ram,
        interpreter: CString::new(config.interpreter.as_str()).map_err(io::Error::other)?,
        command_line,
    });
    confine::install(config, confinement.filesystem)?;
    state.ring = crate::ring::Ring::new()
        .inspect_err(|error| {
            eprintln!("gflux: synchronous file I/O ({error})");
        })
        .ok();
    let pointer = &*state as *const State<'_> as *mut c_void;
    for host_thread in &state.host_threads {
        host_thread.instance.store(pointer, Ordering::Release);
    }
    let filter = confinement.seccomp.then(|| {
        Filter::new(
            state.device_fd,
            state.ring.as_ref().map(|r| r.fd.as_raw_fd()),
            config.packet_network,
        )
    });
    let mut threads = Vec::new();
    for host_thread in &state.host_threads {
        // SAFETY: `state` and its `host_threads` slice stay pinned on the heap until all join.
        match unsafe { Thread::spawn(host_thread) } {
            Ok(thread) => threads.push(thread),
            Err(error) => {
                state.failed.store(true, Ordering::Release);
                state.start.store(START_ABORT, Ordering::Release);
                for thread in threads {
                    thread.join();
                }
                return Err(error);
            }
        }
    }
    let mut start_error = None;
    if let Some(filter) = &filter {
        // All host threads are created but still held at the start gate.
        let deadline = Instant::now() + Duration::from_secs(20);
        while state.bound.load(Ordering::Acquire) != state.host_threads.len() {
            if state.failed.load(Ordering::Acquire) {
                start_error = Some(state.thread_error("host thread setup failed"));
                break;
            }
            if Instant::now() >= deadline {
                start_error = Some(invalid("host thread setup timed out"));
                break;
            }
            std::thread::yield_now();
        }
        if start_error.is_none() {
            start_error = filter.install().err();
        }
    }
    if let Some(error) = start_error {
        state.failed.store(true, Ordering::Release);
        state.start.store(START_ABORT, Ordering::Release);
        for thread in threads {
            thread.join();
        }
        return Err(error);
    }
    if filter.is_some() {
        // The filter pins this descriptor number by denying close. Leave the
        // file to process exit, including when the guest fails to shut down.
        let _ = device.into_raw_fd();
    }
    state.start.store(START_ENTER, Ordering::Release);
    for thread in threads {
        thread.join();
    }
    // No host thread can still borrow the ring. As with the device fd,
    // only process teardown may release a descriptor pinned by seccomp.
    if filter.is_some()
        && let Some(ring) = state.ring.take()
    {
        let _ = ring.fd.into_raw_fd();
    }
    if state.failed.load(Ordering::Acquire) {
        return Err(state.thread_error("host thread startup or teardown failed"));
    }
    let status = state.wait_status.load(Ordering::Acquire);
    if status < 0 {
        return Err(invalid("guest exited without a workload wait status"));
    }
    Ok(if status & 0x7f == 0 {
        (status >> 8) & 255
    } else {
        128 + (status & 0x7f)
    })
}

fn preflight() -> io::Result<()> {
    // The kernel sets this bit only when user-mode FSGSBASE instructions work.
    const HWCAP2_FSGSBASE: u64 = 1 << 1;
    // SAFETY: `getauxval` reads process auxiliary vector entry `AT_HWCAP2`.
    if unsafe { libc::getauxval(libc::AT_HWCAP2) } & HWCAP2_FSGSBASE == 0 {
        return Err(invalid("x86 Linux needs FSGSBASE for host thread TLS"));
    }
    Ok(())
}

struct Thread(libc::pthread_t);
impl Thread {
    /// # Safety
    /// `host_thread` and the `State` it points to must remain live until `join()`.
    unsafe fn spawn(host_thread: &HostThread) -> io::Result<Self> {
        let mut attributes = std::mem::MaybeUninit::<libc::pthread_attr_t>::uninit();
        let mut id = std::mem::MaybeUninit::<libc::pthread_t>::uninit();
        // SAFETY: `attributes` points to writable uninitialized storage.
        let init = unsafe { libc::pthread_attr_init(attributes.as_mut_ptr()) };
        if init != 0 {
            return Err(io::Error::from_raw_os_error(init));
        }
        // SAFETY: `host_thread.stack` is a dedicated page-aligned private mapping.
        let stack = unsafe {
            libc::pthread_attr_setstack(
                attributes.as_mut_ptr(),
                host_thread.stack.address() as *mut c_void,
                host_thread.stack.length(),
            )
        };
        if stack != 0 {
            // SAFETY: `attributes` was initialized by `pthread_attr_init`.
            unsafe {
                libc::pthread_attr_destroy(attributes.as_mut_ptr());
            }
            return Err(io::Error::from_raw_os_error(stack));
        }
        // SAFETY: caller guarantees `host_thread` outlives the spawned thread.
        let result = unsafe {
            libc::pthread_create(
                id.as_mut_ptr(),
                attributes.as_ptr(),
                thread_entry,
                host_thread as *const HostThread as *mut c_void,
            )
        };
        // SAFETY: `attributes` was initialized by `pthread_attr_init`.
        unsafe {
            libc::pthread_attr_destroy(attributes.as_mut_ptr());
        }
        if result != 0 {
            return Err(io::Error::from_raw_os_error(result));
        }
        // SAFETY: `pthread_create` succeeded and initialized `id`.
        let id = unsafe { id.assume_init() };
        Ok(Self(id))
    }

    fn join(self) {
        // SAFETY: `self.0` is a valid joinable pthread handle owned exclusively by `self`.
        if unsafe { libc::pthread_join(self.0, ptr::null_mut()) } != 0 {
            exit_now(1);
        }
    }
}

extern "C" fn thread_entry(argument: *mut c_void) -> *mut c_void {
    // SAFETY: `Thread::spawn` passes a pointer to a live `HostThread` owned by `State`.
    let host_thread = unsafe { &*(argument as *const HostThread) };
    let instance_pointer = host_thread.instance.load(Ordering::Acquire);
    // SAFETY: `State` stays alive on the heap until `run()` joins every host thread.
    let (state, result) = unsafe {
        let state = &*(instance_pointer as *const State<'_>);
        (state, run_cpu(host_thread, state))
    };
    if let Err(error) = result {
        host_thread
            .error
            .store(error.raw_os_error().unwrap_or(libc::EIO), Ordering::Release);
        state.failed.store(true, Ordering::Release);
    }
    // The thread ran on guest stacks; leave without glibc cleanup, whose
    // CLONE_CHILD_CLEARTID still wakes the matching pthread_join.
    // SAFETY: `SYS_exit` terminates only the calling thread cleanly.
    unsafe {
        libc::syscall(libc::SYS_exit, 0);
    }
    exit_now(1);
}

unsafe fn run_cpu(host_thread: &HostThread, state: &State<'_>) -> io::Result<()> {
    cpu::bind_current(host_thread.physical)?;
    disable_host_rseq()?;
    let _signal_host_thread = state.signals.bind_host_thread();
    state.signals.unblock_current()?;
    state.bound.fetch_add(1, Ordering::AcqRel);
    while state.bound.load(Ordering::Acquire) != state.host_threads.len() {
        if state.failed.load(Ordering::Acquire) {
            return Err(invalid("another CPU failed host thread setup"));
        }
        std::thread::yield_now();
    }
    loop {
        match state.start.load(Ordering::Acquire) {
            START_ENTER => break,
            START_ABORT => return Err(invalid("host thread start aborted")),
            _ => std::thread::yield_now(),
        }
    }
    let host = guest_image::HostInfo {
        interpreter: state.interpreter.as_ptr(),
        // SAFETY: `getauxval` reads immutable process auxiliary vector fields.
        hwcap: unsafe { libc::getauxval(libc::AT_HWCAP) },
        // SAFETY: `getauxval` reads immutable process auxiliary vector fields.
        hwcap2: unsafe { libc::getauxval(libc::AT_HWCAP2) },
        main: Some(main_task),
        argument: host_thread.instance.load(Ordering::Acquire),
        wait_status: state.wait_status.as_ptr(),
        cpus: state.host_threads.len() as u32,
        diagnostics_fd: state
            .diagnostics
            .as_ref()
            .map_or(libc::STDERR_FILENO, AsRawFd::as_raw_fd),
        control_fd: state.signals.control.as_raw_fd(),
        device_fd: state.device_fd,
        io_fd: state.ring.as_ref().map_or(-1, |r| r.fd.as_raw_fd()),
        io_params: state
            .ring
            .as_ref()
            .map_or(ptr::null(), |r| ptr::from_ref(&r.params).cast()),
    };
    // The guest restores this thread's stack and TLS on shutdown. A boot
    // error can leave secondary CPUs waiting for the boot CPU.
    // SAFETY: this thread owns `host_thread.logical`; `host` and `state` outlive every CPU.
    if unsafe {
        state
            .kernel
            .start(&host, &state.command_line, host_thread.logical as u32)
    } != 0
    {
        exit_now(1);
    }
    state.retired.fetch_add(1, Ordering::AcqRel);
    let deadline = Instant::now() + Duration::from_secs(5);
    while state.retired.load(Ordering::Acquire) != state.host_threads.len() {
        if Instant::now() >= deadline {
            exit_now(1);
        }
        std::thread::yield_now();
    }
    // `_signal_host_thread` blocks host signals on drop.
    Ok(())
}

unsafe extern "C" fn main_task(argument: *mut c_void) {
    // SAFETY: run keeps the boxed state alive until all host threads join.
    let state = unsafe { &*argument.cast::<State<'_>>() };
    // SAFETY: `main_task` runs as the initialized guest init task.
    let result = unsafe { state.program.execute(state.kernel) };
    if let Err(error) = result {
        let message = format!("[gflux-bootstrap] {error}\n");
        state.diagnose(message.as_bytes());
    }
    // SAFETY: `sync` and `reboot` are guest syscalls taking scalar arguments only.
    unsafe {
        state.kernel.syscall(libc::SYS_sync, [0; 6]);
        state.kernel.syscall(
            libc::SYS_reboot,
            [
                libc::LINUX_REBOOT_MAGIC1 as u32 as usize,
                libc::LINUX_REBOOT_MAGIC2 as u32 as usize,
                libc::LINUX_REBOOT_CMD_POWER_OFF as u32 as usize,
                0,
                0,
                0,
            ],
        );
    }
    exit_now(1);
}

/// Unregister glibc's host rseq area before guest code switches FS/GS bases.
fn disable_host_rseq() -> io::Result<()> {
    // Minimum `struct rseq` size required by `rseq(2)` (glibc 2.35-2.38 reports 20).
    const RSEQ_MIN_SIZE: u32 = 32;
    const RSEQ_FLAG_UNREGISTER: u32 = 1;
    // glibc's x86-64 rseq signature (`RSEQ_SIG`).
    const GLIBC_RSEQ_SIG: u32 = 0x5305_3053;
    const RSEQ_CPU_ID_OFFSET: usize = 4;
    const RSEQ_CPU_ID_REGISTRATION_FAILED: i32 = -2;

    unsafe extern "C" {
        static __rseq_size: u32;
        static __rseq_offset: isize;
    }
    // SAFETY: glibc exports these static TLS metadata symbols when rseq is linked in.
    let (size, offset) = unsafe { (__rseq_size, __rseq_offset) };
    if size == 0 {
        return Ok(());
    }
    let tls: usize;
    // SAFETY: preflight verified user-mode FSGSBASE support.
    unsafe {
        core::arch::asm!("rdfsbase {}", out(reg) tls, options(nostack, preserves_flags));
    }
    let address = (tls as isize).wrapping_add(offset) as usize;
    let rseq_len = size.max(RSEQ_MIN_SIZE);
    // SAFETY: `address` points to this thread's glibc rseq area of at least `rseq_len` bytes.
    if unsafe {
        libc::syscall(
            libc::SYS_rseq,
            address,
            rseq_len,
            RSEQ_FLAG_UNREGISTER,
            GLIBC_RSEQ_SIG,
        )
    } < 0
    {
        return Err(io::Error::last_os_error());
    }
    let cpu_id = (address + RSEQ_CPU_ID_OFFSET) as *mut i32;
    // SAFETY: unregistered rseq area is owned by this thread; mark registration absent.
    unsafe {
        cpu_id.write_volatile(RSEQ_CPU_ID_REGISTRATION_FAILED);
    }
    Ok(())
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
