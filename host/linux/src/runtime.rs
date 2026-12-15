//! One isolated process owns one guest. Each host thread calls the guest
//! entry once and retires before the process releases shared resources.
use crate::exit_now;
use crate::{
    bootstrap::Program, confine, cpu, kernel::Kernel, memory::Mapping, ram, seccomp::Filter,
    signal::Actions,
};
use gflux_abi::{boot::LinuxBoot, linux::guest_image};
use std::cell::UnsafeCell;
use std::ffi::{CString, c_void};
use std::io::{self, Write};
use std::os::fd::{AsRawFd, IntoRawFd, RawFd};
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicPtr, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

/// Host threads wait for the syscall filter before entering the guest.
const START_HOLD: i32 = 0;
const START_ENTER: i32 = 1;
const START_ABORT: i32 = 2;

struct HostThread {
    instance: AtomicPtr<c_void>,
    logical: usize,
    physical: usize,
    stack: Mapping,
    done: AtomicBool,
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
    wait_status: UnsafeCell<i32>,
    ring: Option<crate::ring::Ring>,
    _ram: Mapping,
    command_line: CString,
    interpreter: CString,
}
unsafe impl Sync for State<'_> {}

impl State<'_> {
    fn diagnose(&self, message: &[u8]) {
        if let Some(mut file) = self.diagnostics.as_ref() {
            let _ = file.write_all(message);
        } else {
            let _ = io::stderr().write_all(message);
        }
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
/// When `seccomp` is true, install the host system-call allowlist after all
/// host threads exist and before any of them enters the guest.
pub unsafe fn run(config: &LinuxBoot, seccomp: bool) -> io::Result<i32> {
    if config.version != 1
        || config.cpus.is_empty()
        || config.memory_bytes < 32 << 20
        || config.memory_bytes & 4095 != 0
        || config.arguments.is_empty()
    {
        return Err(invalid("invalid Linux boot contract"));
    }
    let command_line = kernel_command_line(config)?;
    let kernel = unsafe { Kernel::open(Path::new(&config.kernel)) }?;
    preflight(kernel.description())?;
    if config.cpus.len() > kernel.description().max_cpus as usize {
        return Err(invalid("CPU budget exceeds the guest build"));
    }
    cpu::validate(&config.cpus)?;
    let kernel = Box::new(kernel);
    let ram = ram::map(config.memory_bytes)?;
    let signals = Box::new(unsafe { Actions::install(&kernel) }?);
    let mut host_threads = Vec::new();
    for (logical, physical) in config.cpus.iter().map(|&cpu| cpu as usize).enumerate() {
        host_threads.push(HostThread {
            instance: AtomicPtr::new(ptr::null_mut()),
            logical,
            physical,
            stack: Mapping::stack(8 << 20)?,
            done: AtomicBool::new(false),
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
        .open(gflux_abi::linux::abi::DEVICE_PATH)?;
    // SAFETY: REGISTER_RAM takes the length of the live fixed RAM mapping
    // by value. Registration belongs to setup, before guest code can run.
    if unsafe {
        libc::ioctl(
            device.as_raw_fd(),
            gflux_abi::linux::abi::REGISTER_RAM as libc::c_ulong,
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
        wait_status: UnsafeCell::new(-1),
        ring: None,
        _ram: ram,
        interpreter: CString::new(config.interpreter.as_str()).map_err(io::Error::other)?,
        command_line,
    });
    confine::install(config)?;
    state.ring = crate::ring::Ring::new()
        .inspect_err(|error| {
            eprintln!("gflux: synchronous file I/O ({error})");
        })
        .ok();
    let pointer = &*state as *const State<'_> as *mut c_void;
    for host_thread in &state.host_threads {
        host_thread.instance.store(pointer, Ordering::Release);
    }
    let filter = seccomp.then(|| {
        Filter::new(
            state.device_fd,
            state.ring.as_ref().map(|r| r.fd.as_raw_fd()),
            config.packet_network,
        )
    });
    let mut threads = Vec::new();
    for host_thread in &state.host_threads {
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
                start_error = Some(invalid("host thread setup failed"));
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
    for (index, thread) in threads.into_iter().enumerate() {
        if index != 0 {
            let deadline = Instant::now() + Duration::from_secs(20);
            while !state.host_threads[index].done.load(Ordering::Acquire) {
                if Instant::now() >= deadline {
                    exit_now(1);
                }
                std::thread::yield_now();
            }
        }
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
        return Err(invalid("host thread startup or teardown failed"));
    }
    let wait_status = state.wait_status.get();
    let status = unsafe { wait_status.read() };
    if status < 0 {
        return Err(invalid("guest exited without a workload wait status"));
    }
    Ok(if status & 0x7f == 0 {
        (status >> 8) & 255
    } else {
        128 + (status & 0x7f)
    })
}

fn preflight(description: &guest_image::Description) -> io::Result<()> {
    if description.features & guest_image::POSIX_USER_RETURN == 0 {
        return Err(invalid("guest image lacks POSIX user return support"));
    }
    // The kernel sets this bit only when user-mode FSGSBASE instructions work.
    const HWCAP2_FSGSBASE: u64 = 1 << 1;
    if unsafe { libc::getauxval(libc::AT_HWCAP2) } & HWCAP2_FSGSBASE == 0 {
        return Err(invalid("x86 Linux needs FSGSBASE for host thread TLS"));
    }
    Ok(())
}

struct Thread(libc::pthread_t);
impl Thread {
    unsafe fn spawn(host_thread: &HostThread) -> io::Result<Self> {
        let mut attributes = std::mem::MaybeUninit::<libc::pthread_attr_t>::uninit();
        let mut id = std::mem::MaybeUninit::<libc::pthread_t>::uninit();
        let init = unsafe { libc::pthread_attr_init(attributes.as_mut_ptr()) };
        if init != 0 {
            return Err(io::Error::from_raw_os_error(init));
        }
        let stack = unsafe {
            libc::pthread_attr_setstack(
                attributes.as_mut_ptr(),
                host_thread.stack.address() as *mut c_void,
                host_thread.stack.length(),
            )
        };
        let result = unsafe {
            libc::pthread_create(
                id.as_mut_ptr(),
                attributes.as_ptr(),
                thread_entry,
                host_thread as *const HostThread as *mut c_void,
            )
        };
        let result = if stack != 0 { stack } else { result };
        unsafe {
            libc::pthread_attr_destroy(attributes.as_mut_ptr());
        }
        if result != 0 {
            return Err(io::Error::from_raw_os_error(result));
        }
        let id = unsafe { id.assume_init() };
        Ok(Self(id))
    }
    fn join(self) {
        if unsafe { libc::pthread_join(self.0, ptr::null_mut()) } != 0 {
            exit_now(1);
        }
    }
}
extern "C" fn thread_entry(argument: *mut c_void) -> *mut c_void {
    let host_thread = unsafe { &*(argument as *const HostThread) };
    let instance_pointer = host_thread.instance.load(Ordering::Acquire);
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
    host_thread.done.store(true, Ordering::Release);
    // The thread ran on guest stacks; leave without glibc cleanup, whose
    // CLONE_CHILD_CLEARTID still wakes the matching pthread_join.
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
        hwcap: unsafe { libc::getauxval(libc::AT_HWCAP) },
        hwcap2: unsafe { libc::getauxval(libc::AT_HWCAP2) },
        main: Some(main_task),
        argument: host_thread.instance.load(Ordering::Acquire),
        wait_status: state.wait_status.get(),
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
    state.signals.block_current()?;
    Ok(())
}

unsafe extern "C" fn main_task(argument: *mut c_void) {
    // SAFETY: run keeps the boxed state alive until all host threads join.
    let state = unsafe { &*argument.cast::<State<'_>>() };
    let result = unsafe { state.program.execute(state.kernel) };
    if let Err(error) = result {
        let message = format!("[gflux-bootstrap] {error}\n");
        state.diagnose(message.as_bytes());
    }
    unsafe {
        state.kernel.syscall(libc::SYS_sync, [0; 6]);
        state.kernel.syscall(
            libc::SYS_reboot,
            [0xfee1dead, 0x28121969, 0x4321fedc, 0, 0, 0],
        );
    }
    exit_now(1);
}

fn disable_host_rseq() -> io::Result<()> {
    unsafe extern "C" {
        static __rseq_size: u32;
        static __rseq_offset: isize;
    }
    let (size, offset) = unsafe { (__rseq_size, __rseq_offset) };
    if size == 0 {
        return Ok(());
    }
    let tls: usize;
    unsafe {
        core::arch::asm!("rdfsbase {}", out(reg) tls, options(nostack, preserves_flags));
    }
    let address = (tls as isize).wrapping_add(offset) as usize;
    let signature: u32 = 0x53053053;
    if unsafe { libc::syscall(libc::SYS_rseq, address, size, 1, signature) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let cpu_id = (address + 4) as *mut i32;
    unsafe {
        cpu_id.write_volatile(-2);
    }
    Ok(())
}
fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
