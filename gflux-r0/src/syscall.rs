//! Native CPL3 SYSCALL entry. R0-owned per-CPU stack and saved PKRU determine
//! authority; R3's writable task flags do not authorize an R0 operation.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};

use gflux_r0::abi::{
    GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, PATH_COUNTER_COUNT, R0_SYSCALL_NOTIFY_SEND,
    R0_SYSCALL_TAG,
};
use gflux_r0::context;
use gflux_r0::mpk::GFLUX_KERNEL_PKRU;
use gflux_r0::timer::DeadlineTimer;

use crate::smp::InterruptFrame;

const EFER_SCE: u64 = 1;
const RFLAGS_TF: u64 = 1 << 8;
const RFLAGS_IF: u64 = 1 << 9;
const RFLAGS_DF: u64 = 1 << 10;
const RFLAGS_NT: u64 = 1 << 14;
const RFLAGS_AC: u64 = 1 << 18;

// The GS base is a bias from the high-half per-CPU template. Entry assembly
// uses these slots immediately after SWAPGS, before touching an R3 stack.
#[used]
#[unsafe(no_mangle)]
#[unsafe(link_section = ".percpu.20.syscall")]
static GFLUX_SYSCALL_STACK_TOP: AtomicU64 = AtomicU64::new(0);
#[used]
#[unsafe(no_mangle)]
#[unsafe(link_section = ".percpu.20.syscall")]
static GFLUX_SYSCALL_USER_RSP: AtomicU64 = AtomicU64::new(0);

unsafe extern "C" {
    fn gflux_syscall_entry();
}

pub fn set_stack_top(cpu: usize, top: u64) {
    assert!(top != 0 && top.is_multiple_of(16));
    unsafe { crate::percpu::remote(&GFLUX_SYSCALL_STACK_TOP, cpu) }.store(top, Ordering::Release);
}

pub fn install() {
    assert!(crate::percpu::current(&GFLUX_SYSCALL_STACK_TOP).load(Ordering::Acquire) != 0);
    let efer = unsafe { crate::msr::read(crate::msr::IA32_EFER) };
    unsafe {
        crate::msr::write(crate::msr::IA32_EFER, efer | EFER_SCE);
        // SYSRET64: CS = STAR[63:48] + 16, SS = STAR[63:48] + 8.
        let user_base = crate::gdt::USER_CODE_SELECTOR - 16;
        assert_eq!(user_base + 8, crate::gdt::USER_DATA_SELECTOR);
        crate::msr::write(
            crate::msr::IA32_STAR,
            (user_base << 48) | (u64::from(crate::KERNEL_CODE_SELECTOR) << 32),
        );
        crate::msr::write(
            crate::msr::IA32_LSTAR,
            gflux_syscall_entry as *const () as u64,
        );
        crate::msr::write(
            crate::msr::IA32_FMASK,
            RFLAGS_TF | RFLAGS_IF | RFLAGS_DF | RFLAGS_NT | RFLAGS_AC,
        );
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_syscall_bad_return() -> ! {
    crate::println!("[gflux-r0] rejected noncanonical SYSCALL return RIP");
    crate::halt()
}

/// A borrowed view of this worker's authoritative state, never a second copy.
/// Keep the physical per-CPU layout and all publication orderings in SMP.
pub(super) struct LocalState<'a> {
    pub(super) cpu_id: &'a AtomicU64,
    pub(super) lease_owner: &'a AtomicU64,
    pub(super) linux_active: &'a AtomicU64,
    pub(super) linux_gs_base: &'a AtomicU64,
    pub(super) timer: &'a DeadlineTimer,
    pub(super) linux_timer_logged: &'a AtomicBool,
    pub(super) linux_paths: &'a [AtomicU64; PATH_COUNTER_COUNT],
    pub(super) exceptions: &'a crate::exception::Registration,
}

impl LocalState<'_> {
    fn owner(&self) -> u64 {
        self.lease_owner.load(Ordering::Acquire)
    }

    fn count(&self, counter: usize) {
        crate::smp::count_local_path(&self.linux_paths[counter]);
    }

    fn id(&self) -> usize {
        self.cpu_id.load(Ordering::Relaxed) as usize
    }
}

#[unsafe(no_mangle)]
extern "C" fn gflux_syscall_dispatch(frame: *mut InterruptFrame) {
    use gflux_r0::abi::{
        R0_SYSCALL_ABORT, R0_SYSCALL_EXCEPTION_REGISTER, R0_SYSCALL_MM_CREATE,
        R0_SYSCALL_MM_DESTROY, R0_SYSCALL_MM_INVALIDATE, R0_SYSCALL_MM_SWITCH, R0_SYSCALL_PRINT,
        R0_SYSCALL_SET_GSBASE, R0_SYSCALL_TIMER, R0_SYSCALL_UNSUPPORTED_HOST,
    };
    use gflux_r0::abi::{
        R0_SYSCALL_CONSOLE_NOTIFY, R0_SYSCALL_CONSOLE_READ, R0_SYSCALL_CONSOLE_WRITE,
        R0_SYSCALL_MM_ROOT, R0_SYSCALL_PATH_COUNTERS,
    };
    let local = crate::smp::syscall_state();
    let frame = unsafe { &mut *frame };
    if frame.cs & 3 != 3 || frame.rax & R0_SYSCALL_TAG == 0 {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    frame.rax &= !R0_SYSCALL_TAG;
    // Bootstrap CPL3 probes own notification leases before a Linux image is
    // admitted. All calls still share this entry, PKRU check and return path.
    if local.linux_active.load(Ordering::Acquire) == 0 && frame.rax != R0_SYSCALL_NOTIFY_SEND {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    }
    let Ok(original_pkru) = crate::pkru::enter_r0_domain() else {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        return;
    };
    if crate::smp::linux_mpk_filter() && original_pkru != GFLUX_KERNEL_PKRU {
        frame.rax = GATE_PERMISSION_DENIED as u64;
        assert!(crate::pkru::restore_domain(original_pkru));
        return;
    }
    local.count(gflux_r0::abi::PATH_SYSCALLS);
    match frame.rax {
        R0_SYSCALL_NOTIFY_SEND => {
            local.count(gflux_r0::abi::PATH_NOTIFY_SENDS);
            frame.rax = crate::smp::send_notification(frame.rdi, frame.rsi) as u64;
        }
        gflux_r0::abi::R0_SYSCALL_MSIX_CHECK..=gflux_r0::abi::R0_SYSCALL_IRQ_MESSAGE => {
            frame.rax = crate::device_irq::syscall(
                frame.rax,
                frame.rdi,
                frame.rsi,
                frame.rdx,
                local.id() as u8,
            ) as u64;
        }
        gflux_r0::abi::R0_SYSCALL_MMIO_CHECK => {
            frame.rax = crate::pci::check_mmio(frame.rdi, frame.rsi) as u64;
        }
        gflux_r0::abi::R0_SYSCALL_PCI_READ | gflux_r0::abi::R0_SYSCALL_PCI_WRITE => {
            frame.rax = crate::pci::syscall(
                frame.rax == gflux_r0::abi::R0_SYSCALL_PCI_WRITE,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64;
        }
        R0_SYSCALL_CONSOLE_NOTIFY | R0_SYSCALL_CONSOLE_READ | R0_SYSCALL_CONSOLE_WRITE => {
            frame.rax =
                crate::console::syscall(frame.rax, frame.rdi, frame.rsi, local.id() as u8) as u64;
        }
        R0_SYSCALL_PATH_COUNTERS => {
            let counters = local
                .linux_paths
                .each_ref()
                .map(|c| c.load(Ordering::Relaxed));
            let bytes = unsafe {
                core::slice::from_raw_parts(counters.as_ptr().cast(), size_of_val(&counters))
            };
            let length = frame.rsi as usize;
            frame.rax = if length == bytes.len()
                && crate::image::copy_to_kernel_buffer(frame.rdi, &bytes[..length])
            {
                0
            } else {
                GATE_INVALID_ARGUMENT as u64
            };
        }
        R0_SYSCALL_PRINT => frame.rax = print(frame.rdi, frame.rsi) as u64,
        R0_SYSCALL_ABORT => {
            crate::smp::stop_current_linux_worker(frame.rdi);
        }
        R0_SYSCALL_UNSUPPORTED_HOST => {
            crate::println!(
                "[gflux-r0] unsupported Linux host operation: nr={} arg1={:#x} arg2={:#x}",
                frame.rdi,
                frame.rsi,
                frame.rdx
            );
            frame.rax = (-38_i64) as u64;
        }
        R0_SYSCALL_TIMER => {
            local.count(gflux_r0::abi::PATH_TIMER_SYSCALLS);
            if frame.rdi == u64::MAX {
                let claimed = local.timer.claim();
                frame.rax = u64::from(claimed);
                if claimed
                    && !local.linux_timer_logged.load(Ordering::Relaxed)
                    && local
                        .linux_timer_logged
                        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
                        .is_ok()
                {
                    crate::println!(
                        "[gflux-r0] Linux timer delivery acknowledged: vcpu={}",
                        local.id()
                    );
                }
            } else {
                let ticks = (u128::from(frame.rdi) * u128::from(crate::image::runtime_tsc_hz()))
                    .div_ceil(1_000_000_000);
                let armed = u64::try_from(ticks)
                    .is_ok_and(|delta| local.timer.arm(crate::cpu::tsc(), delta));
                frame.rax = if armed {
                    0
                } else {
                    GATE_INVALID_ARGUMENT as u64
                };
            }
        }
        R0_SYSCALL_MM_CREATE => {
            frame.rax = crate::mm::create(local.owner(), frame.rdi, frame.rsi) as u64
        }
        R0_SYSCALL_MM_DESTROY => frame.rax = crate::mm::destroy(local.owner(), frame.rdi) as u64,
        R0_SYSCALL_MM_SWITCH => {
            local.count(gflux_r0::abi::PATH_MM_SWITCHES);
            frame.rax = crate::mm::switch(local.owner(), local.id() as u8, frame.rdi) as u64;
        }
        R0_SYSCALL_MM_ROOT => {
            frame.rax = crate::mm::current_root(local.owner(), local.id() as u8, frame.rdi) as u64
        }
        R0_SYSCALL_MM_INVALIDATE => {
            local.count(gflux_r0::abi::PATH_MM_FENCES);
            frame.rax = crate::mm::invalidate(
                local.owner(),
                local.id() as u8,
                frame.rdi,
                frame.rsi,
                frame.rdx,
            ) as u64
        }
        R0_SYSCALL_SET_GSBASE => {
            // The R0 entry has swapped GS: update the inactive CPL3 base, never
            // this monitor's active per-CPU base. Authorization above must
            // precede the MSR write, including for canonical but hostile input.
            if frame.rdi >= context::USER_LIMIT {
                frame.rax = GATE_INVALID_ARGUMENT as u64;
            } else {
                unsafe { crate::msr::write(crate::msr::IA32_KERNEL_GS_BASE, frame.rdi) };
                local.linux_gs_base.store(frame.rdi, Ordering::Release);
                frame.rax = 0;
            }
        }
        R0_SYSCALL_EXCEPTION_REGISTER => {
            let result = local.exceptions.register(frame.rdi);
            frame.rax = if result == 0 {
                crate::smp::configure_linux_mpk(frame.rsi) as u64
            } else {
                result as u64
            };
        }
        _ => frame.rax = GATE_INVALID_ARGUMENT as u64,
    }
    assert!(crate::pkru::restore_domain(original_pkru));
}

// Keep the large console-copy buffer off the common syscall/IPI stack path.
#[inline(never)]
fn print(address: u64, length: u64) -> i64 {
    let mut buffer = [0_u8; 4096];
    if length == 0 {
        return 0;
    }
    if length > buffer.len() as u64
        || !crate::image::copy_from_kernel_buffer(address, &mut buffer[..length as usize])
    {
        return -14;
    }
    crate::serial::write_bytes(&buffer[..length as usize]);
    length as i64
}
