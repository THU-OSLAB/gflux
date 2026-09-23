//! Linker-defined per-CPU areas and x86-64 `GS_BASE` selection.
//!
//! This follows the ArceOS `percpu` model closely: definitions form one
//! initialized template, initialization copies it into contiguous aligned
//! areas, and the architecture-specific per-CPU register contains an address
//! bias. Current access loads that bias through `%gs`, while remote access
//! computes an address from an explicit logical CPU ID.

use core::alloc::Layout;
use core::arch::asm;
use core::ptr::{copy_nonoverlapping, write_bytes};
use core::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering};

use crate::{MAX_CPUS, msr};

const AREA_ALIGN: usize = 64;

static INITIALIZING: AtomicBool = AtomicBool::new(false);
static INITIALIZED_CPUS: AtomicUsize = AtomicUsize::new(0);

// Like ArceOS's __PERCPU_SELF_PTR, this stores the GS address bias rather than
// the area's absolute address. Keeping it in the template lets current_ptr()
// use the same two-instruction scheme for a non-zero template VMA.
#[used]
#[unsafe(no_mangle)]
#[unsafe(link_section = ".percpu.00.self")]
static GFLUX_PERCPU_SELF: AtomicU64 = AtomicU64::new(0);

unsafe extern "C" {
    static __percpu_template_start: u8;
    static __percpu_template_end: u8;
    static __percpu_stride: u8;
    static __percpu_areas_start: u8;
    static __percpu_areas_end: u8;
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum InitError {
    AlreadyInitializing,
    InvalidLinkerLayout,
}

/// Size of the initialized per-CPU template before cache-line padding.
pub fn area_size() -> usize {
    template_end() - template_start()
}

/// Cache-line-aligned distance between two CPU areas.
pub fn area_stride() -> usize {
    core::ptr::addr_of!(__percpu_stride) as usize
}

/// Number of areas reserved by the linker script.
pub fn area_count() -> usize {
    (areas_end() - areas_start()) / area_stride()
}

/// Layout required for an equivalent caller-provided area allocation.
pub fn area_layout_expected(cpu_count: usize) -> Layout {
    Layout::from_size_align(area_stride() * cpu_count, AREA_ALIGN).unwrap()
}

/// Copies the initialized template into all statically reserved CPU areas.
///
/// This is the static-allocation equivalent of ArceOS `init_in_place()`. It is
/// invoked by the BSP before AP startup and may be called again only while all
/// other CPUs are quiescent, because reinitialization overwrites local state.
pub fn init_in_place() -> Result<usize, InitError> {
    if INITIALIZING
        .compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst)
        .is_err()
    {
        return Err(InitError::AlreadyInitializing);
    }

    let valid = area_size() != 0
        && area_size() <= area_stride()
        && area_stride().is_multiple_of(AREA_ALIGN)
        && area_count() == MAX_CPUS
        && area_layout_expected(MAX_CPUS).size() == areas_end() - areas_start()
        && template_start().is_multiple_of(AREA_ALIGN)
        && areas_start().is_multiple_of(4096)
        && self_symbol_vma() == template_start();
    if !valid {
        crate::println!(
            "[gflux-r0] invalid percpu layout: template={:#x}..{:#x} size={} stride={} areas={:#x}..{:#x} count={} self={:#x}",
            template_start(),
            template_end(),
            area_size(),
            area_stride(),
            areas_start(),
            areas_end(),
            area_count(),
            self_symbol_vma(),
        );
        INITIALIZING.store(false, Ordering::Release);
        return Err(InitError::InvalidLinkerLayout);
    }

    for cpu in 0..area_count() {
        let destination = area_base_unchecked(cpu) as *mut u8;
        unsafe {
            write_bytes(destination, 0, area_stride());
            copy_nonoverlapping(template_start() as *const u8, destination, area_size());
        }
    }

    INITIALIZED_CPUS.store(area_count(), Ordering::Release);
    INITIALIZING.store(false, Ordering::Release);
    Ok(area_count())
}

/// Absolute base address of a CPU's area.
pub fn area_base(cpu: usize) -> usize {
    while INITIALIZING.load(Ordering::Acquire) {
        core::hint::spin_loop();
    }
    assert!(cpu < INITIALIZED_CPUS.load(Ordering::Acquire));
    area_base_unchecked(cpu)
}

/// Returns the absolute area address represented by the current GS bias.
pub fn read_percpu_reg() -> usize {
    let bias = unsafe { msr::read(msr::IA32_GS_BASE) } as usize;
    bias + template_start()
}

/// Writes the current CPU's GS address bias and publishes it in the per-CPU
/// self slot used by fast current-variable access.
///
/// # Safety
///
/// `area` must identify a valid initialized per-CPU area for the current CPU.
pub unsafe fn write_percpu_reg(area: usize) {
    let bias = area
        .checked_sub(template_start())
        .expect("per-CPU area precedes template VMA");
    unsafe {
        msr::write(msr::IA32_GS_BASE, bias as u64);
        asm!(
            "mov qword ptr gs:[offset {SELF}], {bias}",
            SELF = sym GFLUX_PERCPU_SELF,
            bias = in(reg) bias,
            options(nostack, preserves_flags)
        );
    }
}

/// Selects one initialized logical CPU area on the calling CPU.
pub fn init_percpu_reg(cpu: usize) {
    let area = area_base(cpu);
    unsafe { write_percpu_reg(area) };
    assert_eq!(read_percpu_reg(), area);
}

/// Returns the current CPU's copy of a variable from the template.
#[inline(always)]
pub fn current<T: Sync>(template_variable: &'static T) -> &'static T {
    let address = core::ptr::from_ref(template_variable) as usize;
    debug_assert!(address >= template_start());
    debug_assert!(address + size_of::<T>() <= template_end());
    let pointer = current_bias() + address;
    unsafe { &*(pointer as *const T) }
}

/// Returns another CPU's copy. The caller must ensure the CPU ID is valid and
/// that synchronization prevents data races.
pub unsafe fn remote<T: Sync>(template_variable: &'static T, cpu: usize) -> &'static T {
    let address = core::ptr::from_ref(template_variable) as usize;
    let offset = address
        .checked_sub(template_start())
        .expect("per-CPU variable is outside the template");
    assert!(offset + size_of::<T>() <= area_size());
    unsafe { &*((area_base(cpu) + offset) as *const T) }
}

#[inline(always)]
fn current_bias() -> usize {
    let bias: usize;
    unsafe {
        asm!(
            "mov {}, qword ptr gs:[offset {SELF}]",
            out(reg) bias,
            SELF = sym GFLUX_PERCPU_SELF,
            options(nostack, preserves_flags, readonly)
        );
    }
    bias
}

// A Rust pointer to a distinct static is assumed not to equal the linker
// section-start symbol even when both have the same numeric VMA. Obtain the
// symbol value through opaque assembly, matching ArceOS's percpu_symbol_vma
// intent. RIP-relative LEA preserves a high-half VMA instead of truncating it.
fn self_symbol_vma() -> usize {
    let address: usize;
    unsafe {
        asm!(
            "lea {}, [rip + {SELF}]",
            out(reg) address,
            SELF = sym GFLUX_PERCPU_SELF,
            options(nostack, preserves_flags, readonly)
        );
    }
    address
}

fn area_base_unchecked(cpu: usize) -> usize {
    areas_start() + cpu * area_stride()
}

fn template_start() -> usize {
    core::ptr::addr_of!(__percpu_template_start) as usize
}

fn template_end() -> usize {
    core::ptr::addr_of!(__percpu_template_end) as usize
}

fn areas_start() -> usize {
    core::ptr::addr_of!(__percpu_areas_start) as usize
}

fn areas_end() -> usize {
    core::ptr::addr_of!(__percpu_areas_end) as usize
}
