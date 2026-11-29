//! One borrowed LibOS ABI, retained for the complete worker lifetime.
use gflux_abi::native::{self, Description, Host, Operations};
use libloading::Library;
use std::ffi::{CStr, c_char, c_int, c_void};
use std::io;
use std::path::Path;

type Start = unsafe extern "C" fn(*const Host, *const c_char) -> c_int;
type Secondary = unsafe extern "C" fn(c_int);
type Syscall = unsafe extern "C" fn(c_int, i64, i64, i64, i64, i64, i64) -> i64;
type Exec = unsafe extern "C" fn(*const c_char, *mut *mut c_char, *mut *mut c_char) -> i64;
type Signal = unsafe extern "C" fn(c_int, *mut c_void, *mut c_void, u32, c_int, c_int) -> c_int;
type Empty = unsafe extern "C" fn();

pub struct Kernel {
    description: Description,
    start: Start,
    secondary: Option<Secondary>,
    syscall: Syscall,
    exec: Exec,
    signal: Signal,
    uaccess: Option<unsafe extern "C" fn() -> c_int>,
    #[cfg(target_arch = "x86_64")]
    lock_rewrite: Empty,
    #[cfg(target_arch = "x86_64")]
    unlock_rewrite: Empty,
    pub(crate) syscall_fast: *const c_void,
    pub(crate) syscall_entry: *const c_void,
    pub(crate) syscall_dispatch: *const c_void,
    pub(crate) sigreturn_entry: *const c_void,
    pub(crate) interrupt_entry: *const c_void,
    #[cfg(target_arch = "x86_64")]
    pub(crate) synthetic_entry: *const c_void,
    _library: Library,
}

// Entry calls are serialized by CPU ownership and the LibOS's own locks. The
// loader and its immutable function pointers remain alive until all CPUs join.
unsafe impl Send for Kernel {}
unsafe impl Sync for Kernel {}

impl Kernel {
    /// # Safety
    /// Load only a trusted, locally built LibOS artifact. ELF constructors have
    /// native host authority, just as the executable owning this backend does.
    pub unsafe fn open(path: &Path) -> io::Result<Self> {
        let library = unsafe { Library::new(path) }.map_err(load_error)?;
        let describe: unsafe extern "C" fn() -> *const Description =
            unsafe { symbol(&library, c"gflux_native_describe")? };
        let pointer = unsafe { describe() };
        if pointer.is_null() {
            return Err(invalid("LibOS returned no ABI description"));
        }
        let description = unsafe { pointer.read() };
        validate(&description)?;
        let secondary = if description.features & native::SMP != 0 {
            Some(unsafe { symbol(&library, c"flux_start_kernel_secondary")? })
        } else {
            None
        };
        let uaccess = if description.features & native::MPK != 0 {
            Some(unsafe { symbol(&library, c"flux_mpk_uaccess_init")? })
        } else {
            None
        };
        let kernel = Self {
            description,
            start: unsafe { symbol(&library, c"gflux_native_start")? },
            secondary,
            syscall: unsafe { symbol(&library, c"flux_syscall_env")? },
            exec: unsafe { symbol(&library, c"flux_kernel_exec")? },
            signal: unsafe { symbol(&library, c"flux_signal_handler")? },
            uaccess,
            #[cfg(target_arch = "x86_64")]
            lock_rewrite: unsafe { symbol(&library, c"flux_rewrite_state_lock")? },
            #[cfg(target_arch = "x86_64")]
            unlock_rewrite: unsafe { symbol(&library, c"flux_rewrite_state_unlock")? },
            syscall_fast: unsafe { symbol::<Empty>(&library, c"flux_syscall_fast")? }
                as *const c_void,
            syscall_entry: unsafe { symbol::<Empty>(&library, c"flux_syscall")? } as *const c_void,
            syscall_dispatch: unsafe { symbol::<Empty>(&library, c"flux_syscall_dispatch")? }
                as *const c_void,
            sigreturn_entry: unsafe {
                symbol::<Empty>(&library, c"flux_syscall_sigreturn_nostack")?
            } as *const c_void,
            interrupt_entry: unsafe { symbol::<Empty>(&library, c"flux_uintr_handler")? }
                as *const c_void,
            #[cfg(target_arch = "x86_64")]
            synthetic_entry: unsafe { symbol::<Empty>(&library, c"flux_uintr_signal_stack")? }
                as *const c_void,
            _library: library,
        };
        unsafe {
            share_image_data(kernel.start as *const c_void)?;
        }
        Ok(kernel)
    }

    pub fn description(&self) -> &Description {
        &self.description
    }

    /// # Safety
    /// Caller owns CPU zero, registered its native context and retains every
    /// pointer in Host until all LibOS CPUs and deferred entries have retired.
    pub unsafe fn start(&self, host: &Host, command_line: &CStr) -> i32 {
        unsafe { (self.start)(host, command_line.as_ptr()) }
    }

    /// # Safety
    /// The caller owns this logical CPU's registered context and saved exit
    /// frame. CPU zero must be entering the same instance.
    pub unsafe fn start_secondary(&self, cpu: usize) {
        unsafe {
            self.secondary
                .expect("SMP ABI admitted before CPU creation")(cpu as c_int);
        }
    }

    /// # Safety
    /// Call only from an active LibOS kernel context. Pointer arguments must
    /// obey the specified Linux syscall's access and lifetime rules.
    pub unsafe fn syscall(&self, number: i64, arguments: [usize; 6]) -> i64 {
        unsafe {
            (self.syscall)(
                number as c_int,
                arguments[0] as i64,
                arguments[1] as i64,
                arguments[2] as i64,
                arguments[3] as i64,
                arguments[4] as i64,
                arguments[5] as i64,
            )
        }
    }

    /// # Safety
    /// The kernel init task owns this call and all strings and pointer vectors
    /// remain live through exec. Successful exec may leave through the saved
    /// backend exit frame instead of returning along this stack.
    pub unsafe fn exec(&self, path: &CStr, argv: *mut *mut c_char, env: *mut *mut c_char) -> i64 {
        unsafe { (self.exec)(path.as_ptr(), argv, env) }
    }

    /// # Safety
    /// Entry assembly restored host TLS and captured native metadata before
    /// this dispatch. The signal frame is writable for the whole call.
    pub unsafe fn signal(
        &self,
        signal: i32,
        info: *mut c_void,
        frame: *mut c_void,
        rights: u32,
        cpu: i32,
        enabled: i32,
    ) -> i32 {
        unsafe { (self.signal)(signal, info, frame, rights, cpu, enabled) }
    }

    /// # Safety
    /// Called once from the initialized init task with kernel rights open.
    pub unsafe fn initialize_uaccess(&self) -> io::Result<()> {
        if let Some(initialize) = self.uaccess
            && unsafe { initialize() } < 0
        {
            return Err(invalid("LibOS rejected protection-domain uaccess setup"));
        }
        Ok(())
    }

    /// # Safety
    /// Native host TLS must be active. The caller must not hold this lock or
    /// leave the frame through a non-local kernel exit while the guard lives.
    #[cfg(target_arch = "x86_64")]
    pub unsafe fn rewrite_guard(&self) -> RewriteGuard<'_> {
        unsafe {
            (self.lock_rewrite)();
        }
        RewriteGuard(self)
    }
}

#[cfg(target_arch = "x86_64")]
pub struct RewriteGuard<'a>(&'a Kernel);
#[cfg(target_arch = "x86_64")]
impl Drop for RewriteGuard<'_> {
    fn drop(&mut self) {
        unsafe {
            (self.0.unlock_rewrite)();
        }
    }
}

unsafe fn symbol<T: Copy>(library: &Library, name: &CStr) -> io::Result<T> {
    unsafe { library.get::<T>(name.to_bytes_with_nul()) }
        .map(|value| *value)
        .map_err(load_error)
}

fn validate(description: &Description) -> io::Result<()> {
    let architecture = native::X86;
    // Older hosts interpret host.uipi as UITT rows. Version the fd-table
    // layout so they reject a signal image before binding its resources.
    let signal_ipi = description.features & native::SIGNAL_IPI != 0;
    let (version, uipi_bytes) = if signal_ipi {
        (
            native::SIGNAL_VERSION,
            std::mem::size_of::<std::ffi::c_int>(),
        )
    } else {
        (native::VERSION, std::mem::size_of::<native::X86Uipi>())
    };
    if description.magic != native::MAGIC
        || description.version != version
        || description.arch != architecture
        || description.reserved != 0
        || description.bytes as usize != std::mem::size_of::<Description>()
        || description.host_bytes as usize != std::mem::size_of::<Host>()
        || description.ops_bytes as usize != std::mem::size_of::<Operations>()
        || description.uipi_bytes as usize != uipi_bytes
        || description.max_cpus == 0
        || description.max_cpus > 1024
        || description.rodata_address & 4095 != 0
        || description.rodata_address == 0
        || description.physical_base & 4095 != 0
        || description.physical_base == 0
        || description.signal_slots == 0
        || description.signal_slots > 64
    {
        return Err(invalid("incompatible native LibOS ABI"));
    }
    if description.features & native::SMP == 0 && description.max_cpus != 1 {
        return Err(invalid("single-CPU LibOS advertises multiple CPUs"));
    }
    Ok(())
}

fn invalid(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

fn load_error(error: libloading::Error) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, error)
}

#[derive(Clone, Copy, Default)]
struct Segment {
    address: usize,
    bytes: usize,
    flags: u32,
    kind: u32,
}

struct ImageSegments {
    base: usize,
    entries: [Segment; 32],
    count: usize,
    overflow: bool,
}

unsafe extern "C" fn image_segments(
    info: *mut libc::dl_phdr_info,
    _size: usize,
    output: *mut c_void,
) -> c_int {
    let info = unsafe { &*info };
    let output = unsafe { &mut *(output as *mut ImageSegments) };
    if info.dlpi_addr as usize != output.base {
        return 0;
    }
    for index in 0..usize::from(info.dlpi_phnum) {
        let header = unsafe { &*info.dlpi_phdr.add(index) };
        if header.p_type != libc::PT_GNU_RELRO
            && !(header.p_type == libc::PT_LOAD && header.p_flags & libc::PF_W != 0)
        {
            continue;
        }
        if header.p_memsz == 0 {
            continue;
        }
        if output.count == output.entries.len() {
            output.overflow = true;
            return 1;
        }
        let Some(start) = output.base.checked_add(header.p_vaddr as usize) else {
            output.overflow = true;
            return 1;
        };
        let Some(raw_end) = start.checked_add(header.p_memsz as usize) else {
            output.overflow = true;
            return 1;
        };
        let end = if header.p_type == libc::PT_GNU_RELRO {
            raw_end & !4095
        } else if let Some(rounded) = raw_end.checked_add(4095) {
            rounded & !4095
        } else {
            output.overflow = true;
            return 1;
        };
        if end <= (start & !4095) {
            continue;
        }
        output.entries[output.count] = Segment {
            address: start & !4095,
            bytes: end - (start & !4095),
            flags: header.p_flags,
            kind: header.p_type,
        };
        output.count += 1;
    }
    1
}

// The ELF loader remains the mapping owner. Replace writable LOAD backing
// before the first kernel CPU runs, then restore its GNU_RELRO protection.
// Ordinary MAP_PRIVATE DSO data would acquire a second COW layer in host mm
// views and split scheduler/global state between LibOS processes.
unsafe fn share_image_data(symbol: *const c_void) -> io::Result<()> {
    let mut info: libc::Dl_info = unsafe { std::mem::zeroed() };
    if unsafe { libc::dladdr(symbol, &mut info) } == 0 {
        return Err(invalid("LibOS image base is unavailable"));
    }
    let mut segments = ImageSegments {
        base: info.dli_fbase as usize,
        entries: [Segment::default(); 32],
        count: 0,
        overflow: false,
    };
    unsafe {
        libc::dl_iterate_phdr(Some(image_segments), &mut segments as *mut _ as *mut c_void);
    }
    if segments.overflow || segments.count == 0 {
        return Err(invalid("invalid LibOS writable segment table"));
    }
    for segment in &segments.entries[..segments.count] {
        if segment.kind != libc::PT_LOAD {
            continue;
        }
        let staging = crate::memory::Mapping::shared(segment.bytes)?;
        unsafe {
            std::ptr::copy_nonoverlapping(
                segment.address as *const u8,
                staging.address() as *mut u8,
                segment.bytes,
            );
        }
        let moved = unsafe {
            libc::mremap(
                staging.address() as *mut c_void,
                segment.bytes,
                segment.bytes,
                libc::MREMAP_MAYMOVE | libc::MREMAP_FIXED,
                segment.address as *mut c_void,
            )
        };
        if moved == libc::MAP_FAILED {
            return Err(io::Error::last_os_error());
        }
        let _ = staging.into_raw();
        let protection = libc::PROT_READ
            | libc::PROT_WRITE
            | if segment.flags & libc::PF_X != 0 {
                libc::PROT_EXEC
            } else {
                0
            };
        if unsafe { libc::mprotect(moved, segment.bytes, protection) } != 0 {
            return Err(io::Error::last_os_error());
        }
    }
    for segment in &segments.entries[..segments.count] {
        if segment.kind == libc::PT_GNU_RELRO
            && unsafe {
                libc::mprotect(
                    segment.address as *mut c_void,
                    segment.bytes,
                    libc::PROT_READ,
                )
            } != 0
        {
            return Err(io::Error::last_os_error());
        }
    }
    Ok(())
}

/// # Safety
/// Called once in the isolated worker before creating threads or publishing
/// mutable runtime state. The native executable's data becomes shared backing.
pub unsafe fn share_runtime_globals() -> io::Result<()> {
    unsafe { share_image_data(share_runtime_globals as *const c_void) }
}
