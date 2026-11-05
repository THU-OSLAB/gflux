//! Versioned in-process contract between the Rust Linux backend and the LibOS.
//! Kernel-module wire structures remain in their own stable Linux UAPI.
use core::ffi::{c_char, c_int, c_void};

pub const MAGIC: u32 = 0x4746_4e31;
pub const VERSION: u16 = 1;
pub const X86: u16 = 1;
pub const RISCV: u16 = 2;
pub const UINTR: u32 = 1;
pub const MPK: u32 = 2;
pub const UMM: u32 = 4;
pub const SMP: u32 = 8;
pub const FNET: u32 = 16;
pub const SPDK: u32 = 32;
pub const DIRECT_LIBC: u32 = 64;
pub const EXEC_CONTROL: u32 = 128;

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
    pub uipi_bytes: u32,
    pub physical_base: u64,
    pub rodata_address: u64,
    pub return_address: u64,
    pub return_bytes: u64,
    pub application_rights: u32,
    pub kernel_key: u32,
    pub application_key: u32,
    pub shared_key: u32,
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
    pub spdk: *mut c_void,
    pub uipi: *mut c_void,
    pub main: Option<unsafe extern "C" fn(*mut c_void)>,
    pub fsbases: *mut u64,
    pub possible_cpus: c_int,
    pub cpus: c_int,
    pub wait_status: *mut c_int,
    pub counter_hz: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Compare64 {
    pub address: u64,
    pub lhs: u64,
    pub length: u32,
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
    pub protection_fault: Option<unsafe extern "C" fn(c_int, *mut c_void, *mut Compare64) -> c_int>,
    pub admit_exec: Option<unsafe extern "C" fn(*mut c_void, u64) -> c_int>,
    pub invalidate_exec: Option<unsafe extern "C" fn(*mut c_void, u64, bool) -> c_int>,
}

pub const VECTOR_TIMER: usize = 1;
pub const VECTOR_SIGNAL: usize = 2;
pub const VECTOR_IPI: usize = 3;
pub const VECTORS: usize = 8;

#[repr(C)]
#[derive(Default)]
pub struct X86Uipi {
    pub tables: [*mut c_int; VECTORS],
}

#[repr(C)]
#[derive(Default)]
pub struct RiscvUipi {
    pub page: *mut u64,
    pub receiver: u64,
}

const _: () = assert!(core::mem::size_of::<Description>() == 88);
const _: () = assert!(core::mem::size_of::<Host>() == 88);
const _: () = assert!(core::mem::size_of::<Operations>() == 96);
const _: () = assert!(core::mem::size_of::<Compare64>() == 24);

pub const SIGNAL_COOKIE_TAG: u64 = 0x4658_5549_4e54_0000;
pub const SIGNAL_COOKIE_MASK: u64 = 0xffff_ffff_ffff_0000;
pub const SIGNAL_COOKIE_VALID: u64 = 1 << 15;
pub const SIGNAL_COOKIE_ENABLED: u64 = 1 << 14;
pub const SIGNAL_COOKIE_CPU: u64 = (1 << 14) - 1;
pub const SIGNAL_SLOTS: usize = 64;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct UintrSetup {
    pub handler: u64,
    pub host_tls: u64,
    pub signal_stack: u64,
    pub signal_slot_bytes: u64,
    pub logical_cpu: i32,
    pub reserved: u32,
    pub synthetic_handler: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct RiscvGate {
    pub offset: u64,
    pub host_tp: u64,
    pub host_gp: u64,
    pub stack: u64,
    pub phase: u64,
    pub t0: u64,
    pub t1: u64,
    pub t2: u64,
    pub sp: u64,
    pub cpu: u64,
    pub return_frame: u64,
    pub pcpu: u64,
}

#[repr(C)]
#[derive(Default)]
pub struct RiscvBinding {
    pub gate: RiscvGate,
    pub interrupt_fd: i64,
    pub protection_fd: i64,
}

const _: () = assert!(core::mem::size_of::<UintrSetup>() == 48);
const _: () = assert!(core::mem::size_of::<RiscvGate>() == 96);
const _: () = assert!(core::mem::size_of::<RiscvBinding>() == 112);
