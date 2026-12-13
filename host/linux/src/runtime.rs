//! One isolated process owns one guest instance. CPU leases and register
//! contexts are established before entry and retired before resource teardown.
#[cfg(feature = "ring2")]
use crate::ram::Arena;
use crate::{
    arch::x86 as arch,
    bootstrap::Program,
    confine, cpu,
    device::Module,
    kernel::Kernel,
    memory::{Mapping, PageSize},
    seccomp::Filter,
    signal::Actions,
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
    module: &'a Module,
    signals: &'a Actions<'a>,
    program: Program,
    diagnostics: Option<std::fs::File>,
    host_threads: Box<[HostThread]>,
    bound: AtomicUsize,
    start: AtomicI32,
    failed: AtomicBool,
    retired: AtomicUsize,
    wait_status: UnsafeCell<i32>,
    #[cfg(feature = "ring2")]
    arena: Arena,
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
    #[cfg(target_arch = "x86_64")]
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
/// The kernel library is trusted code. Call at most once, before other threads
/// or host signal registrations are created.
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
    let kernel = unsafe { Kernel::open(Path::new(&config.kernel))? };
    preflight(kernel.description())?;
    if config.cpus.len() > kernel.description().max_cpus as usize {
        return Err(invalid("CPU budget exceeds the guest build"));
    }
    let cpu_list = config
        .cpus
        .iter()
        .map(u32::to_string)
        .collect::<Vec<_>>()
        .join(",");
    let placement = cpu::Placement::parse(&cpu_list, kernel.description().max_cpus as usize)?;
    placement.validate_allowed()?;
    let kernel = Box::new(kernel);
    let config = Box::new(config.clone());
    #[cfg(feature = "ring2")]
    let arena = Arena::create(
        usize::try_from(config.memory_bytes)
            .map_err(|_| invalid("guest RAM size exceeds the address space"))?,
    )?;
    let module = Box::new(Module::open(config.cpus.len())?);
    let signals = Box::new(unsafe { Actions::install(&kernel)? });
    let mut host_threads = Vec::new();
    for (logical, physical) in placement.cpus().iter().copied().enumerate() {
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
        module: &module,
        signals: &signals,
        program: Program::prepare(&config)?,
        diagnostics,
        host_threads: host_threads.into_boxed_slice(),
        bound: AtomicUsize::new(0),
        start: AtomicI32::new(START_HOLD),
        failed: AtomicBool::new(false),
        retired: AtomicUsize::new(0),
        wait_status: UnsafeCell::new(-1),
        #[cfg(feature = "ring2")]
        arena,
        host: UnsafeCell::new(guest_image::Host::default()),
        operations: operations(diagnostics_fd, signals.control.as_raw_fd()),
        counter_hz: config.counter_hz,
        interpreter: CString::new(config.interpreter.as_str()).map_err(io::Error::other)?,
        command_line,
    });
    confine::install(&config)?;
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
        match unsafe { Thread::spawn(host_thread) } {
            Ok(thread) => threads.push(thread),
            Err(error) => {
                state.failed.store(true, Ordering::Release);
                state.start.store(START_ABORT, Ordering::Release);
                for thread in threads {
                    unsafe {
                        thread.join();
                    }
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
            unsafe {
                thread.join();
            }
        }
        return Err(error);
    }
    state.start.store(START_ENTER, Ordering::Release);
    for (index, thread) in threads.into_iter().enumerate() {
        if index != 0 {
            let deadline = Instant::now() + Duration::from_secs(20);
            while !state.host_threads[index].done.load(Ordering::Acquire) {
                if Instant::now() >= deadline {
                    unsafe {
                        libc::_exit(1);
                    }
                }
                std::thread::yield_now();
            }
        }
        unsafe {
            thread.join();
        }
    }
    // No CPU can enter these callbacks after its host thread registration retires.
    drop(active);
    if state.failed.load(Ordering::Acquire) {
        return Err(invalid("host thread startup or teardown failed"));
    }
    let status = unsafe { state.wait_status.get().read() };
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
    if (description.features & guest_image::RING2 != 0) != cfg!(feature = "ring2") {
        return Err(invalid(
            "guest image ring2 capability does not match the host build",
        ));
    }
    #[cfg(target_arch = "x86_64")]
    {
        let source = std::fs::read_to_string("/proc/cpuinfo")?;
        let flags = source
            .lines()
            .find(|line| line.starts_with("flags"))
            .and_then(|line| line.split_once(':'))
            .map(|(_, flags)| flags)
            .unwrap_or("");
        for feature in ["fsgsbase"] {
            if !flags.split_whitespace().any(|flag| flag == feature) {
                return Err(invalid("x86 Linux needs FSGSBASE for host thread TLS"));
            }
        }
    }
    Ok(())
}

struct Thread(libc::pthread_t);
impl Thread {
    unsafe fn spawn(host_thread: &HostThread) -> io::Result<Self> {
        let mut attributes = unsafe { std::mem::zeroed() };
        let mut id = unsafe { std::mem::zeroed() };
        let init = unsafe { libc::pthread_attr_init(&mut attributes) };
        if init != 0 {
            return Err(io::Error::from_raw_os_error(init));
        }
        let stack = unsafe {
            libc::pthread_attr_setstack(
                &mut attributes,
                host_thread.stack.address() as *mut c_void,
                host_thread.stack.len(),
            )
        };
        let result = if stack != 0 {
            stack
        } else {
            unsafe {
                libc::pthread_create(
                    &mut id,
                    &attributes,
                    thread_entry,
                    host_thread as *const HostThread as *mut c_void,
                )
            }
        };
        unsafe {
            libc::pthread_attr_destroy(&mut attributes);
        }
        if result != 0 {
            return Err(io::Error::from_raw_os_error(result));
        }
        Ok(Self(id))
    }
    unsafe fn join(self) {
        if unsafe { libc::pthread_join(self.0, ptr::null_mut()) } != 0 {
            unsafe {
                libc::_exit(1);
            }
        }
    }
}

extern "C" fn thread_entry(argument: *mut c_void) -> *mut c_void {
    let host_thread = unsafe { &*(argument as *const HostThread) };
    let state = unsafe { &*(host_thread.instance.load(Ordering::Acquire) as *const State<'_>) };
    let result = unsafe { run_cpu(host_thread, state) };
    if let Err(error) = result {
        host_thread
            .error
            .store(error.raw_os_error().unwrap_or(libc::EIO), Ordering::Release);
        state.failed.store(true, Ordering::Release);
    }
    host_thread.done.store(true, Ordering::Release);
    // The thread ran guest kernel code on guest stacks; leave without
    // unwinding through glibc's thread cleanup. The kernel's
    // CLONE_CHILD_CLEARTID still wakes the matching pthread_join.
    unsafe {
        libc::syscall(libc::SYS_exit, 0);
        libc::_exit(1);
    }
}

unsafe fn run_cpu(host_thread: &HostThread, state: &State<'_>) -> io::Result<()> {
    cpu::bind_current(host_thread.physical)?;
    disable_host_rseq()?;
    let _signal_host_thread = state.signals.bind_host_thread();
    unsafe {
        (*host_thread.context.get()).host_tls = arch::tls();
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
    unsafe {
        arch::gflux_enter_kernel(
            host_thread.context.get(),
            enter,
            host_thread as *const HostThread as *mut c_void,
        );
    }
    if !host_thread.exited.load(Ordering::Acquire) {
        unsafe {
            libc::_exit(1);
        }
    }
    state.retired.fetch_add(1, Ordering::AcqRel);
    let deadline = Instant::now() + Duration::from_secs(5);
    while state.retired.load(Ordering::Acquire) != state.host_threads.len() {
        if Instant::now() >= deadline {
            unsafe {
                libc::_exit(1);
            }
        }
        std::thread::yield_now();
    }
    state.signals.block_current()?;
    Ok(())
}

unsafe extern "C" fn enter(argument: *mut c_void) {
    let host_thread = unsafe { &*(argument as *const HostThread) };
    let state = unsafe { instance() };
    if host_thread.logical == 0 {
        let host = guest_image::Host {
            interpreter: state.interpreter.as_ptr(),
            hwcap: unsafe { libc::getauxval(libc::AT_HWCAP) },
            hwcap2: unsafe { libc::getauxval(libc::AT_HWCAP2) },
            operations: &state.operations,
            reserved: 0,
            main: Some(main_task),
            possible_cpus: state.module.possible_cpus() as i32,
            cpus: state.host_threads.len() as i32,
            wait_status: state.wait_status.get(),
            counter_hz: state.counter_hz,
        };
        unsafe {
            state.host.get().write(host);
            state.kernel.start(&*state.host.get(), &state.command_line);
        }
    } else {
        unsafe {
            state.kernel.start_secondary(host_thread.logical);
        }
    }
    unsafe {
        libc::_exit(1);
    }
}

unsafe fn instance() -> &'static State<'static> {
    let pointer = ACTIVE.load(Ordering::Acquire);
    if pointer.is_null() {
        unsafe {
            libc::_exit(1);
        }
    }
    unsafe { &*(pointer as *const State<'static>) }
}

unsafe extern "C" fn main_task(_argument: *mut c_void) {
    let state = unsafe { instance() };
    if let Err(error) = unsafe { state.program.execute(state.kernel) } {
        let message = format!("[gflux-bootstrap] {error}\n");
        state.diagnose(message.as_bytes());
    }
    unsafe {
        state.kernel.syscall(libc::SYS_sync, [0; 6]);
        state.kernel.syscall(
            libc::SYS_reboot,
            [0xfee1dead, 0x28121969, 0x4321fedc, 0, 0, 0],
        );
        libc::_exit(1);
    }
}

fn operations(diagnostics_fd: i32, control_fd: i32) -> host_ops::Operations {
    host_ops::Operations {
        diagnostics_fd,
        control_fd,
        leave: Some(leave),
        allocate: Some(allocate),
        free: Some(free),
        pages: Some(pages),
    }
}
unsafe extern "C" fn leave(cpu: i32) {
    let state = unsafe { instance() };
    if cpu < 0 || cpu as usize >= state.host_threads.len() {
        unsafe {
            libc::_exit(1);
        }
    }
    let host_thread = &state.host_threads[cpu as usize];
    host_thread.exited.store(true, Ordering::Release);
    unsafe {
        arch::gflux_leave_kernel(host_thread.context.get());
    }
}
unsafe extern "C" fn allocate(bytes: u64) -> *mut c_void {
    let Ok(layout) = std::alloc::Layout::from_size_align(bytes.max(1) as usize, 64) else {
        return ptr::null_mut();
    };
    unsafe { std::alloc::alloc(layout).cast() }
}
unsafe extern "C" fn free(_pointer: *mut c_void) {}
#[cfg(feature = "ring2")]
unsafe extern "C" fn pages(
    hint: *mut c_void,
    bytes: u64,
    alignment: u64,
    flags: i32,
) -> *mut c_void {
    if flags & 0xffff != 0 {
        return ptr::null_mut();
    }
    if flags & 0x20000 != 0 {
        let message = b"gflux-host-linux: ring2 guest RAM does not support static huge pages\n";
        unsafe { instance() }.diagnose(message);
        return ptr::null_mut();
    }
    let Ok(bytes) = usize::try_from(bytes) else {
        return ptr::null_mut();
    };
    let page = if alignment >= 1 << 30 {
        PageSize::Huge1G
    } else if alignment >= 2 << 20 {
        PageSize::Huge2M
    } else {
        PageSize::Base
    };
    let arena = &unsafe { instance() }.arena;
    let hint = hint as usize;
    let address = match arena.chunk(hint, bytes, page) {
        Ok(address) => address,
        Err(_) if page != PageSize::Base => match arena.chunk(hint, bytes, PageSize::Base) {
            Ok(address) => address,
            Err(_) => return ptr::null_mut(),
        },
        Err(_) => return ptr::null_mut(),
    };
    address as *mut c_void
}

#[cfg(not(feature = "ring2"))]
unsafe extern "C" fn pages(
    hint: *mut c_void,
    bytes: u64,
    alignment: u64,
    flags: i32,
) -> *mut c_void {
    if flags & 0xffff != 0 {
        return ptr::null_mut();
    }
    let static_huge = flags & 0x20000 != 0;
    if static_huge
        && (flags & 0x10000 != 0 || (hint as usize | bytes as usize) & ((2 << 20) - 1) != 0)
    {
        return ptr::null_mut();
    }
    let page = if static_huge {
        PageSize::Huge2M
    } else if alignment >= 1 << 30 {
        PageSize::Huge1G
    } else if alignment >= 2 << 20 {
        PageSize::Huge2M
    } else {
        PageSize::Base
    };
    let map = |size| {
        Mapping::physical(
            (!hint.is_null()).then_some(hint as usize),
            bytes as usize,
            size,
        )
    };
    let (region, actual) = match map(page) {
        Ok(region) => (region, page),
        Err(_) if !static_huge && page != PageSize::Base => match map(PageSize::Base) {
            Ok(region) => (region, PageSize::Base),
            Err(_) => return ptr::null_mut(),
        },
        Err(_) => return ptr::null_mut(),
    };
    if static_huge && !region.fully_resident().unwrap_or(false) {
        return ptr::null_mut();
    }
    if !static_huge && actual != PageSize::Base && region.lock().is_err() {
        return ptr::null_mut();
    }
    region.into_raw().0.as_ptr().cast()
}
fn disable_host_rseq() -> io::Result<()> {
    unsafe extern "C" {
        static __rseq_size: u32;
        static __rseq_offset: isize;
    }
    let size = unsafe { __rseq_size };
    if size == 0 {
        return Ok(());
    }
    let address = (arch::tls() as isize).wrapping_add(unsafe { __rseq_offset }) as usize;
    let signature: u32 = 0x53053053;
    if unsafe { libc::syscall(libc::SYS_rseq, address, size, 1, signature) } < 0 {
        return Err(io::Error::last_os_error());
    }
    unsafe {
        ((address + 4) as *mut i32).write_volatile(-2);
    }
    Ok(())
}
fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}
