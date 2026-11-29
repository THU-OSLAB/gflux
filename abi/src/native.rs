//! Versioned in-process contract between the host Linux runtime and the guest.
//! Kernel-module wire structures remain in their own stable Linux UAPI.
use core::ffi::{c_char, c_int, c_void};

pub const MAGIC: u32 = 0x4746_4e31;
pub const VERSION: u16 = 1;
pub const X86: u16 = 1;
pub const SMP: u32 = 8;
pub const DIRECT_LIBC: u32 = 64;
pub const POSIX_USER_RETURN: u32 = 256;
pub const EVENT_WORKER_IRQ: c_int = -1;
pub const EVENT_TIMER: c_int = 0;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
#[cfg_attr(feature = "serde", derive(serde::Serialize, serde::Deserialize))]
pub struct Description {
    pub magic: u32,
    pub version: u16,
    pub arch: u16,
    pub bytes: u32,
    pub features: u32,
    pub max_cpus: u32,
    pub host_bytes: u32,
    pub ops_bytes: u32,
    pub irq_bytes: u32,
    pub physical_base: u64,
    pub rodata_address: u64,
    pub return_address: u64,
    pub return_bytes: u64,
    pub signal_slots: u32,
    pub reserved: u32,
}

#[repr(C)]
#[derive(Default)]
pub struct Host {
    pub interpreter: *const c_char,
    pub hwcap: u64,
    pub hwcap2: u64,
    pub operations: *const Operations,
    pub irq_endpoints: *mut c_int,
    pub main: Option<unsafe extern "C" fn(*mut c_void)>,
    pub fsbases: *mut u64,
    pub possible_cpus: c_int,
    pub cpus: c_int,
    pub wait_status: *mut c_int,
    pub counter_hz: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct TimerArgs {
    pub cpu: c_int,
    pub oneshot: c_int,
}

#[repr(C)]
#[derive(Default)]
pub struct Operations {
    pub print: Option<unsafe extern "C" fn(*const c_char, c_int)>,
    pub panic: Option<unsafe extern "C" fn()>,
    pub leave: Option<unsafe extern "C" fn(c_int)>,
    pub allocate: Option<unsafe extern "C" fn(u64) -> *mut c_void>,
    pub free: Option<unsafe extern "C" fn(*mut c_void)>,
    pub pages: Option<unsafe extern "C" fn(*mut c_void, u64, u64, c_int) -> *mut c_void>,
    pub timer: Option<unsafe extern "C" fn(*mut TimerArgs) -> *mut c_void>,
    pub arm_timer: Option<unsafe extern "C" fn(*mut c_void, u64) -> c_int>,
    pub register_ipi: Option<unsafe extern "C" fn(c_int, c_int) -> c_int>,
}

const _: () = assert!(core::mem::size_of::<Description>() == 72);
const _: () = assert!(core::mem::size_of::<Host>() == 80);
const _: () = assert!(core::mem::size_of::<Operations>() == 72);

pub const SIGNAL_COOKIE_TAG: u64 = 0x4658_5549_4e54_0000;
pub const SIGNAL_COOKIE_MASK: u64 = 0xffff_ffff_ffff_0000;
pub const SIGNAL_COOKIE_VALID: u64 = 1 << 15;
pub const SIGNAL_COOKIE_ENABLED: u64 = 1 << 14;
pub const SIGNAL_COOKIE_CPU: u64 = (1 << 14) - 1;
pub const SIGNAL_SLOTS: usize = 64;
