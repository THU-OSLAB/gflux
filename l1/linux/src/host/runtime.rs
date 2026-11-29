//! One isolated process owns one LibOS instance. CPU leases and register
//! contexts are established before entry and retired before resource teardown.
use crate::{
    arena,
    bootstrap::Program,
    cpu,
    device::{Module, Registration},
    exec::Engine,
    host::arch::x86 as arch,
    kernel::Kernel,
    memory::{Mapping, PageSize},
    protection::{Gates, Protection},
    signal::{Actions, SignalStack},
    timer::{self, Timer},
    uipi::Routes,
};
use gflux_abi::{bootstrap::LinuxBoot, native};
use std::cell::UnsafeCell;
use std::ffi::{CString, c_void};
use std::io;
use std::os::fd::AsRawFd;
use std::os::unix::fs::OpenOptionsExt;
use std::path::Path;
use std::ptr;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicPtr, AtomicUsize, Ordering};

static ACTIVE: AtomicPtr<c_void> = AtomicPtr::new(ptr::null_mut());

struct Active;
impl Drop for Active {
    fn drop(&mut self) {
        ACTIVE.store(ptr::null_mut(), Ordering::Release);
    }
}

struct Worker {
    instance: AtomicPtr<c_void>,
    logical: usize,
    physical: usize,
    context: UnsafeCell<arch::ExitContext>,
    stack: Mapping,
    exited: AtomicBool,
    done: AtomicBool,
    error: AtomicI32,
}
unsafe impl Sync for Worker {}

struct State<'a> {
    kernel: &'a Kernel,
    protection: &'a Protection,
    engine: &'a Engine<'a>,
    module: &'a Module,
    signals: &'a Actions<'a>,
    routes: &'a Routes,
    timers: Box<[Timer]>,
    program: Program,
    diagnostics: Option<std::fs::File>,
    workers: Box<[Worker]>,
    bound: AtomicUsize,
    failed: AtomicBool,
    retired: AtomicUsize,
    fsbases: Box<[UnsafeCell<u64>]>,
    wait_status: UnsafeCell<i32>,
    host: UnsafeCell<native::Host>,
    operations: native::Operations,
    command_line: CString,
    interpreter: CString,
    counter_hz: u64,
}
unsafe impl Sync for State<'_> {}

fn kernel_command_line(config: &LinuxBoot) -> io::Result<CString> {
    let mut line = format!(
        "{} mem={} dma_size={}",
        config.command_line, config.memory_bytes, config.dma_bytes
    );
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
/// The kernel library is trusted native code, and this isolated process has
/// completed the kmod exec bootstrap. Call at most once, before other threads
/// or native signal registrations are created.
pub unsafe fn run(config: &LinuxBoot) -> io::Result<i32> {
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
        return Err(invalid("CPU budget exceeds the LibOS build"));
    }
    let cpu_list = config
        .cpus
        .iter()
        .map(u32::to_string)
        .collect::<Vec<_>>()
        .join(",");
    let placement = cpu::Placement::parse(&cpu_list, kernel.description().max_cpus as usize)?;
    placement.validate_allowed()?;
    // Forked host views must observe one runtime state, not ELF/private-heap COW.
    unsafe {
        crate::kernel::share_runtime_globals()?;
    }
    arena::initialize(kernel.description().physical_base as usize)?;
    let kernel = Box::new(kernel);
    let config = Box::new(config.clone());
    let signal_ipi = kernel.description().features & native::SIGNAL_IPI != 0;
    let module = Box::new(if signal_ipi {
        Module::open_for_signals(config.cpus.len())?
    } else {
        Module::open(config.cpus.len())?
    });
    let protection = Box::new(Protection::acquire(kernel.description())?);
    let _gates = Gates::publish(&kernel, &protection)?;
    let routes = Box::new(if signal_ipi {
        Routes::signals(placement.cpus().len())
    } else {
        Routes::new(&module, placement.cpus())?
    });
    let signals =
        Box::new(unsafe { Actions::install(&kernel, placement.cpus().len(), &[timer::SIGNAL])? });
    let engine = Box::new(Engine::new(&kernel, &protection)?);
    let timers: Box<[Timer]> = placement
        .cpus()
        .iter()
        .map(|physical| Timer::new(native::VECTOR_TIMER * module.possible_cpus() + physical))
        .collect();
    let mut workers = Vec::new();
    for (logical, physical) in placement.cpus().iter().copied().enumerate() {
        workers.push(Worker {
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
    let state = Box::new(State {
        kernel: &kernel,
        protection: &protection,
        engine: &engine,
        module: &module,
        signals: &signals,
        routes: &routes,
        timers,
        program: Program::prepare(&config)?,
        diagnostics: config
            .diagnostics
            .as_ref()
            .map(|path| {
                std::fs::OpenOptions::new()
                    .write(true)
                    .create_new(true)
                    .mode(0o600)
                    .open(path)
            })
            .transpose()?,
        workers: workers.into_boxed_slice(),
        bound: AtomicUsize::new(0),
        failed: AtomicBool::new(false),
        retired: AtomicUsize::new(0),
        fsbases: (0..config.cpus.len()).map(|_| UnsafeCell::new(0)).collect(),
        wait_status: UnsafeCell::new(-1),
        host: UnsafeCell::new(native::Host::default()),
        operations: operations(),
        counter_hz: config.counter_hz,
        interpreter: CString::new(config.interpreter.as_str()).map_err(io::Error::other)?,
        command_line,
    });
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
        return Err(invalid("a LibOS instance is already active"));
    }
    let active = Active;
    for worker in &state.workers {
        worker.instance.store(pointer, Ordering::Release);
    }
    let mut threads = Vec::new();
    for worker in &state.workers {
        match unsafe { Thread::spawn(worker) } {
            Ok(thread) => threads.push(thread),
            Err(error) => {
                state.failed.store(true, Ordering::Release);
                for thread in threads {
                    unsafe {
                        thread.join();
                    }
                }
                return Err(error);
            }
        }
    }
    for (index, thread) in threads.into_iter().enumerate() {
        if index != 0 {
            let deadline = timer::now_ns() + 20_000_000_000;
            while !state.workers[index].done.load(Ordering::Acquire) {
                if timer::now_ns() >= deadline {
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
    // No CPU can enter these callbacks after its native registration retires.
    drop(active);
    if state.failed.load(Ordering::Acquire) {
        return Err(invalid("native CPU startup or teardown failed"));
    }
    let status = unsafe { state.wait_status.get().read() };
    if status < 0 {
        return Err(invalid("LibOS exited without a workload wait status"));
    }
    Ok(if status & 0x7f == 0 {
        (status >> 8) & 255
    } else {
        128 + (status & 0x7f)
    })
}

fn preflight(description: &native::Description) -> io::Result<()> {
    if description.features & native::SIGNAL_IPI != 0 {
        if description.features & native::POSIX_USER_RETURN == 0 {
            return Err(invalid("signal IRQ image lacks POSIX user return support"));
        }
        if description.features & (native::UINTR | native::MPK) != 0 {
            return Err(invalid("inconsistent software IRQ image features"));
        }
    }
    if description.features & (native::FNET | native::SPDK) != 0 {
        return Err(invalid(
            "accelerated IO requires its configured Rust IO service",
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
        if description.features & native::UINTR != 0
            && core::arch::x86_64::__cpuid_count(7, 0).edx & (1 << 5) == 0
        {
            return Err(invalid("x86 Linux requires UINTR hardware"));
        }
        // The module owns UINTR enablement; upstream Linux may omit that
        // feature from /proc/cpuinfo even when CPUID advertises the hardware.
        for feature in ["fsgsbase"] {
            if !flags.split_whitespace().any(|flag| flag == feature) {
                return Err(invalid("x86 Linux needs FSGSBASE for worker TLS"));
            }
        }
        if description.features & native::MPK != 0
            && !flags.split_whitespace().any(|flag| flag == "pku")
        {
            return Err(invalid("LibOS protection build requires host PKU"));
        }
    }
    Ok(())
}

struct Thread(libc::pthread_t);
impl Thread {
    unsafe fn spawn(worker: &Worker) -> io::Result<Self> {
        let mut attributes = unsafe { std::mem::zeroed() };
        let mut id = unsafe { std::mem::zeroed() };
        let init = unsafe { libc::pthread_attr_init(&mut attributes) };
        if init != 0 {
            return Err(io::Error::from_raw_os_error(init));
        }
        let stack = unsafe {
            libc::pthread_attr_setstack(
                &mut attributes,
                worker.stack.address() as *mut c_void,
                worker.stack.len(),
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
                    worker as *const Worker as *mut c_void,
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
    let worker = unsafe { &*(argument as *const Worker) };
    let state = unsafe { &*(worker.instance.load(Ordering::Acquire) as *const State<'_>) };
    let result = unsafe { run_cpu(worker, state) };
    if let Err(error) = result {
        worker
            .error
            .store(error.raw_os_error().unwrap_or(libc::EIO), Ordering::Release);
        state.failed.store(true, Ordering::Release);
    }
    worker.done.store(true, Ordering::Release);
    // Avoid glibc cleanup machinery after synthetic host-mm switching. The
    // kernel's CLONE_CHILD_CLEARTID still wakes the matching pthread_join.
    unsafe {
        libc::syscall(libc::SYS_exit, 0);
        libc::_exit(1);
    }
}

unsafe fn run_cpu(worker: &Worker, state: &State<'_>) -> io::Result<()> {
    cpu::bind_current(worker.physical)?;
    disable_host_rseq()?;
    let stack = SignalStack::install()?;
    let _signal_worker = if state.kernel.description().features & (native::UINTR | native::MPK) == 0
    {
        Some(state.signals.bind_worker(worker.logical)?)
    } else {
        None
    };
    let signal_ipi = state.kernel.description().features & native::SIGNAL_IPI != 0;
    let registration = if signal_ipi {
        state.routes.bind(state.module, worker.logical)?;
        None
    } else {
        Some(Registration::bind(state.kernel, worker.logical, &stack)?)
    };
    unsafe {
        (*worker.context.get()).host_tls = arch::tls();
        *state.fsbases[worker.logical].get() = arch::tls() as u64;
    }
    let timer_binding = state.timers[worker.logical].bind(worker.logical)?;
    let rights = state.protection.enter_current_cpu();
    state.signals.unblock_current()?;
    state.bound.fetch_add(1, Ordering::AcqRel);
    while state.bound.load(Ordering::Acquire) != state.workers.len() {
        if state.failed.load(Ordering::Acquire) {
            return Err(invalid("another CPU failed native setup"));
        }
        std::thread::yield_now();
    }
    unsafe {
        if !signal_ipi {
            arch::enable_notifications();
        }
        arch::gflux_enter_kernel(
            worker.context.get(),
            enter,
            worker as *const Worker as *mut c_void,
        );
    }
    if !worker.exited.load(Ordering::Acquire) {
        unsafe {
            libc::_exit(1);
        }
    }
    state.retired.fetch_add(1, Ordering::AcqRel);
    let deadline = timer::now_ns() + 5_000_000_000;
    while state.retired.load(Ordering::Acquire) != state.workers.len() {
        if timer::now_ns() >= deadline {
            unsafe {
                libc::_exit(1);
            }
        }
        std::thread::yield_now();
    }
    unsafe {
        if !signal_ipi {
            arch::disable_notifications();
        }
    }
    state.signals.block_current()?;
    drop(timer_binding);
    drop(registration);
    drop(rights);
    drop(stack);
    Ok(())
}

unsafe extern "C" fn enter(argument: *mut c_void) {
    let worker = unsafe { &*(argument as *const Worker) };
    let state = unsafe { instance() };
    if worker.logical == 0 {
        let host = native::Host {
            interpreter: state.interpreter.as_ptr(),
            hwcap: unsafe { libc::getauxval(libc::AT_HWCAP) },
            hwcap2: unsafe { libc::getauxval(libc::AT_HWCAP2) },
            operations: &state.operations,
            spdk: ptr::null_mut(),
            uipi: state.routes.address(),
            main: Some(main_task),
            fsbases: state.fsbases.as_ptr() as *mut u64,
            possible_cpus: state.module.possible_cpus() as i32,
            cpus: state.workers.len() as i32,
            wait_status: state.wait_status.get(),
            counter_hz: state.counter_hz,
        };
        unsafe {
            state.host.get().write(host);
            state.kernel.start(&*state.host.get(), &state.command_line);
        }
    } else {
        unsafe {
            state.kernel.start_secondary(worker.logical);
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
    state.signals.mark_ready();
    if state.module.finish_shared_setup().is_err() {
        unsafe {
            libc::_exit(1);
        }
    }
    let _ = unsafe { state.program.execute(state.kernel) };
    unsafe {
        state.kernel.syscall(libc::SYS_sync, [0; 6]);
        state.kernel.syscall(
            libc::SYS_reboot,
            [0xfee1dead, 0x28121969, 0x4321fedc, 0, 0, 0],
        );
        libc::_exit(1);
    }
}

fn operations() -> native::Operations {
    native::Operations {
        print: Some(print),
        panic: Some(fatal),
        leave: Some(leave),
        allocate: Some(allocate),
        free: Some(free),
        pages: Some(pages),
        timer: Some(timer_alloc),
        arm_timer: Some(timer_arm),
        register_ipi: Some(register_ipi),
        protection_fault: Some(protection_fault),
        admit_exec: Some(admit_exec),
        invalidate_exec: Some(invalidate_exec),
    }
}
unsafe extern "C" fn print(message: *const libc::c_char, length: i32) {
    if message.is_null() || length <= 0 {
        return;
    }
    let fd = unsafe { instance() }
        .diagnostics
        .as_ref()
        .map_or(libc::STDERR_FILENO, AsRawFd::as_raw_fd);
    let mut offset = 0;
    while offset < length as usize {
        let result =
            unsafe { libc::write(fd, message.add(offset).cast(), length as usize - offset) };
        if result < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        if result <= 0 {
            break;
        }
        offset += result as usize;
    }
}
unsafe extern "C" fn fatal() {
    unsafe {
        libc::_exit(1);
    }
}
unsafe extern "C" fn leave(cpu: i32) {
    let state = unsafe { instance() };
    if cpu < 0 || cpu as usize >= state.workers.len() {
        unsafe {
            libc::_exit(1);
        }
    }
    let worker = &state.workers[cpu as usize];
    worker.exited.store(true, Ordering::Release);
    unsafe {
        arch::gflux_leave_kernel(worker.context.get());
    }
}
unsafe extern "C" fn allocate(bytes: u64) -> *mut c_void {
    let Ok(layout) = std::alloc::Layout::from_size_align(bytes.max(1) as usize, 64) else {
        return ptr::null_mut();
    };
    unsafe { std::alloc::alloc(layout).cast() }
}
unsafe extern "C" fn free(_pointer: *mut c_void) {}
unsafe extern "C" fn pages(
    hint: *mut c_void,
    bytes: u64,
    alignment: u64,
    flags: i32,
) -> *mut c_void {
    let state = unsafe { instance() };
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
    if unsafe {
        state.protection.kernel(
            region.address(),
            region.len(),
            libc::PROT_READ | libc::PROT_WRITE,
        )
    }
    .is_err()
    {
        return ptr::null_mut();
    }
    region.into_raw().0.as_ptr().cast()
}
unsafe extern "C" fn timer_alloc(arguments: *mut native::TimerArgs) -> *mut c_void {
    if arguments.is_null() {
        return ptr::null_mut();
    }
    let args = unsafe { *arguments };
    let state = unsafe { instance() };
    if args.cpu < 0 || args.cpu as usize >= state.timers.len() || args.oneshot == 0 {
        return ptr::null_mut();
    }
    &state.timers[args.cpu as usize] as *const Timer as *mut c_void
}
unsafe extern "C" fn timer_arm(timer: *mut c_void, delta: u64) -> i32 {
    if timer.is_null() {
        return -libc::EINVAL;
    }
    unsafe { &*(timer as *const Timer) }
        .program(delta)
        .unwrap_or_else(|error| -error.raw_os_error().unwrap_or(libc::EINVAL))
}
unsafe extern "C" fn register_ipi(cpu: i32, vector: i32) -> i32 {
    unsafe { instance() }.routes.validate_ipi(cpu, vector)
}
unsafe extern "C" fn protection_fault(
    signal: i32,
    context: *mut c_void,
    comparison: *mut native::Compare64,
) -> i32 {
    unsafe { instance().engine.fault(signal, context, comparison) }
}
unsafe extern "C" fn admit_exec(address: *mut c_void, bytes: u64) -> i32 {
    match unsafe { instance().engine.admit(address as usize, bytes as usize) } {
        Ok(()) => 0,
        Err(_) => -libc::ENOEXEC,
    }
}
unsafe extern "C" fn invalidate_exec(address: *mut c_void, bytes: u64, restore: bool) -> i32 {
    match unsafe {
        instance()
            .engine
            .invalidate(address as usize, bytes as usize, restore)
    } {
        Ok(()) => 0,
        Err(_) => -libc::EINVAL,
    }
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

/// Reserve a due timer notification. Older LibOS images need a hardware post.
pub(crate) fn timer_expired(logical: usize, hardware_post: bool) -> bool {
    let state = unsafe { instance() };
    state.timers[logical].deliver(timer::now_ns(), |index| {
        if hardware_post {
            unsafe { arch::notify(index) };
        }
    })
}
