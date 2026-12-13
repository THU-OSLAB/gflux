//! One isolated process owns one guest instance. CPU leases and register
//! contexts are established before entry and retired before resource teardown.
use crate::exit_now;
use crate::{
    arch::x86 as arch, bootstrap::Program, confine, cpu, kernel::Kernel, memory::Mapping, ram,
    seccomp::Filter, signal::Actions,
};
use gflux_abi::{
    boot::LinuxBoot,
    linux::{guest_image, host_ops},
};
use std::cell::UnsafeCell;
use std::ffi::{CString, c_void};
use std::io::{self, Write};
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicPtr, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

static ACTIVE: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());

/// Host threads wait for the syscall filter before entering the guest.
const START_HOLD: i32 = 0;
const START_ENTER: i32 = 1;
const START_ABORT: i32 = 2;

struct Active;
impl Drop for Active {
    fn drop(&mut self) {
        ACTIVE.store(ptr::null_mut(), Ordering::Release);
    }
}

struct HostThread {
    instance: AtomicPtr<c_void>,
    logical: usize,
    physical: usize,
    context: UnsafeCell<arch::ExitContext>,
    stack: Mapping,
    exited: AtomicBool,
    done: AtomicBool,
    error: AtomicI32,
}
unsafe impl Sync for HostThread {}

struct State<'a> {
    kernel: &'a Kernel,
    signals: &'a Actions<'a>,
    program: Program,
    diagnostics: Option<std::fs::File>,
    host_threads: Box<[HostThread]>,
    bound: AtomicUsize,
    start: AtomicI32,
    failed: AtomicBool,
    retired: AtomicUsize,
    wait_status: UnsafeCell<i32>,
    _ram: Mapping,
    host: UnsafeCell<guest_image::Host>,
    operations: host_ops::Operations,
    command_line: CString,
    interpreter: CString,
    counter_hz: u64,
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
    let mut line = format!("{} mem={}", config.command_line, config.memory_bytes);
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
    // SAFETY: run's caller guarantees the boot config names a trusted local guest artifact.
    let kernel = unsafe { Kernel::open(Path::new(&config.kernel)) }?;
    preflight(kernel.description())?;
    if config.cpus.len() > kernel.description().max_cpus as usize {
        return Err(invalid("CPU budget exceeds the guest build"));
    }
    cpu::validate(&config.cpus)?;
    let kernel = Box::new(kernel);
    let ram = ram::map(config.memory_bytes)?;
    // SAFETY: one process signal instance; kernel outlives it and threads join first.
    let signals = Box::new(unsafe { Actions::install(&kernel) }?);
    let mut host_threads = Vec::new();
    for (logical, physical) in config.cpus.iter().map(|&cpu| cpu as usize).enumerate() {
        host_threads.push(HostThread {
            instance: AtomicPtr::new(ptr::null_mut()),
            logical,
            physical,
            context: UnsafeCell::new(arch::ExitContext::default()),
            stack: Mapping::stack(8 << 20)?,
            exited: AtomicBool::new(false),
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
    let diagnostics_fd = diagnostics
        .as_ref()
        .map_or(libc::STDERR_FILENO, AsRawFd::as_raw_fd);
    let state = Box::new(State {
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
        _ram: ram,
        host: UnsafeCell::new(guest_image::Host::default()),
        operations: operations(diagnostics_fd, signals.control.as_raw_fd()),
        counter_hz: config.counter_hz,
        interpreter: CString::new(config.interpreter.as_str()).map_err(io::Error::other)?,
        command_line,
    });
    confine::install(config)?;
    let pointer = &*state as *const State<'_> as *mut c_void;
    if ACTIVE
        .compare_exchange(
            ptr::null_mut(),
            pointer,
            Ordering::AcqRel,
            Ordering::Acquire,
        )
        .is_err()
    {
        return Err(invalid("a guest instance is already active"));
    }
    let active = Active;
    for host_thread in &state.host_threads {
        host_thread.instance.store(pointer, Ordering::Release);
    }
    let filter = seccomp.then(Filter::new);
    let mut threads = Vec::new();
    for host_thread in &state.host_threads {
        // SAFETY: state owns host_thread and stack until join; ACTIVE and instance published.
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
    // No CPU can enter these callbacks after its host thread registration retires.
    drop(active);
    if state.failed.load(Ordering::Acquire) {
        return Err(invalid("host thread startup or teardown failed"));
    }
    let wait_status = state.wait_status.get();
    // SAFETY: all host threads joined, so wait_status is initialized and unshared.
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
    if (description.features & guest_image::DETACH != 0) != cfg!(feature = "detach") {
        return Err(invalid(
            "guest image mm backend does not match the host build",
        ));
    }
    // The kernel sets this bit only when user-mode FSGSBASE instructions work.
    const HWCAP2_FSGSBASE: u64 = 1 << 1;
    // SAFETY: getauxval reads the loader-saved auxv for a constant tag.
    if unsafe { libc::getauxval(libc::AT_HWCAP2) } & HWCAP2_FSGSBASE == 0 {
        return Err(invalid("x86 Linux needs FSGSBASE for host thread TLS"));
    }
    Ok(())
}

struct Thread(libc::pthread_t);
impl Thread {
    /// # Safety
    /// `host_thread` and its stack outlive the thread; active State stays published.
    unsafe fn spawn(host_thread: &HostThread) -> io::Result<Self> {
        let mut attributes = std::mem::MaybeUninit::<libc::pthread_attr_t>::uninit();
        let mut id = std::mem::MaybeUninit::<libc::pthread_t>::uninit();
        // SAFETY: pthread_attr_init initializes the writable POD attributes.
        let init = unsafe { libc::pthread_attr_init(attributes.as_mut_ptr()) };
        if init != 0 {
            return Err(io::Error::from_raw_os_error(init));
        }
        // SAFETY: attributes is initialized; the stack mapping stays mapped until join.
        let stack = unsafe {
            libc::pthread_attr_setstack(
                attributes.as_mut_ptr(),
                host_thread.stack.address() as *mut c_void,
                host_thread.stack.length(),
            )
        };
        // SAFETY: attributes initialized; host_thread outlives the thread; id is output.
        let result = unsafe {
            libc::pthread_create(
                id.as_mut_ptr(),
                attributes.as_ptr(),
                thread_entry,
                host_thread as *const HostThread as *mut c_void,
            )
        };
        let result = if stack != 0 { stack } else { result };
        // SAFETY: attributes was initialized above and is not used after destroy.
        unsafe {
            libc::pthread_attr_destroy(attributes.as_mut_ptr());
        }
        if result != 0 {
            return Err(io::Error::from_raw_os_error(result));
        }
        // SAFETY: pthread_create returned 0, so id is initialized.
        let id = unsafe { id.assume_init() };
        Ok(Self(id))
    }
    fn join(self) {
        // SAFETY: self came from pthread_create and is consumed here, so joined once.
        if unsafe { libc::pthread_join(self.0, ptr::null_mut()) } != 0 {
            exit_now(1);
        }
    }
}
extern "C" fn thread_entry(argument: *mut c_void) -> *mut c_void {
    // SAFETY: argument is the HostThread passed by spawn, kept alive until join.
    let host_thread = unsafe { &*(argument as *const HostThread) };
    let instance_pointer = host_thread.instance.load(Ordering::Acquire);
    // SAFETY: State is published and alive until join; this thread owns its context.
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
    // SAFETY: SYS_exit is allowlisted and exits this host thread without unwinding.
    unsafe {
        libc::syscall(libc::SYS_exit, 0);
    }
    exit_now(1);
}

/// # Safety
/// Each HostThread has one owning thread; state is the active instance with kernel/signals set.
unsafe fn run_cpu(host_thread: &HostThread, state: &State<'_>) -> io::Result<()> {
    cpu::bind_current(host_thread.physical)?;
    disable_host_rseq()?;
    let _signal_host_thread = state.signals.bind_host_thread();
    let host_tls = arch::tls();
    let context = host_thread.context.get();
    // SAFETY: this thread owns host_thread.context and sets host_tls before entry.
    unsafe {
        (*context).host_tls = host_tls;
    }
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
    // SAFETY: context is set up above and lives until join; enter is its guest C entry.
    unsafe {
        arch::gflux_enter_kernel(
            host_thread.context.get(),
            enter,
            host_thread as *const HostThread as *mut c_void,
        );
    }
    if !host_thread.exited.load(Ordering::Acquire) {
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

/// # Safety
/// `argument` must point to the active State's HostThread for this CPU thread.
unsafe extern "C" fn enter(argument: *mut c_void) {
    // SAFETY: argument is this thread's HostThread; ACTIVE publishes the active State.
    let (host_thread, state) = unsafe { (&*(argument as *const HostThread), instance()) };
    if host_thread.logical == 0 {
        // SAFETY: getauxval reads the loader-saved auxv for constant tags.
        let (hwcap, hwcap2) = unsafe {
            (
                libc::getauxval(libc::AT_HWCAP),
                libc::getauxval(libc::AT_HWCAP2),
            )
        };
        let host = guest_image::Host {
            interpreter: state.interpreter.as_ptr(),
            hwcap,
            hwcap2,
            operations: &state.operations,
            reserved: 0,
            main: Some(main_task),
            cpus: state.host_threads.len() as i32,
            wait_status: state.wait_status.get(),
            counter_hz: state.counter_hz,
        };
        let host_slot = state.host.get();
        // SAFETY: CPU zero initializes state.host once; Host pointers outlive guest CPUs.
        unsafe {
            host_slot.write(host);
            state.kernel.start(&*host_slot, &state.command_line);
        }
    } else {
        // SAFETY: this host thread is registered for host_thread.logical's CPU.
        unsafe {
            state.kernel.start_secondary(host_thread.logical);
        }
    }
    exit_now(1);
}
/// # Safety
/// Call only while run holds its Active guard; the reference must not outlive it.
unsafe fn instance() -> &'static State<'static> {
    let pointer = ACTIVE.load(Ordering::Acquire);
    if pointer.is_null() {
        exit_now(1);
    }
    // SAFETY: pointer is the live Box<State> owned by the active run.
    unsafe { &*(pointer as *const State<'static>) }
}

/// # Safety
/// Called by the guest ABI as the main task in active guest kernel context.
unsafe extern "C" fn main_task(_argument: *mut c_void) {
    // SAFETY: main_task runs under an active State whose Program::execute is valid.
    let (state, result) = unsafe {
        let state = instance();
        (state, state.program.execute(state.kernel))
    };
    if let Err(error) = result {
        let message = format!("[gflux-bootstrap] {error}\n");
        state.diagnose(message.as_bytes());
    }
    // SAFETY: still in active guest kernel context; both calls take scalar arguments.
    unsafe {
        state.kernel.syscall(libc::SYS_sync, [0; 6]);
        state.kernel.syscall(
            libc::SYS_reboot,
            [0xfee1dead, 0x28121969, 0x4321fedc, 0, 0, 0],
        );
    }
    exit_now(1);
}
fn operations(diagnostics_fd: i32, control_fd: i32) -> host_ops::Operations {
    host_ops::Operations {
        diagnostics_fd,
        control_fd,
        leave: Some(leave),
    }
}
/// # Safety
/// Called through the host-call ABI on the host thread owning `cpu` after entry.
unsafe extern "C" fn leave(cpu: i32) {
    // SAFETY: leave runs as a guest callback during an active run.
    let state = unsafe { instance() };
    if cpu < 0 || cpu as usize >= state.host_threads.len() {
        exit_now(1);
    }
    let host_thread = &state.host_threads[cpu as usize];
    host_thread.exited.store(true, Ordering::Release);
    // SAFETY: context was saved by gflux_enter_kernel on this host thread.
    unsafe {
        arch::gflux_leave_kernel(host_thread.context.get());
    }
}
fn disable_host_rseq() -> io::Result<()> {
    unsafe extern "C" {
        static __rseq_size: u32;
        static __rseq_offset: isize;
    }
    // SAFETY: glibc defines both as plain statics describing the rseq area.
    let (size, offset) = unsafe { (__rseq_size, __rseq_offset) };
    if size == 0 {
        return Ok(());
    }
    let address = (arch::tls() as isize).wrapping_add(offset) as usize;
    let signature: u32 = 0x53053053;
    // SAFETY: address is this thread's writable rseq area; remaining args are scalars.
    if unsafe { libc::syscall(libc::SYS_rseq, address, size, 1, signature) } < 0 {
        return Err(io::Error::last_os_error());
    }
    let cpu_id = (address + 4) as *mut i32;
    // SAFETY: offset 4 is cpu_id within this thread's registered rseq area.
    unsafe {
        cpu_id.write_volatile(-2);
    }
    Ok(())
}
fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
