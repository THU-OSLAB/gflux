//! Per-CPU application transitions and event delivery for host/uos.
use core::arch::asm;
use core::mem::{offset_of, transmute};
use core::sync::atomic::{AtomicU64, Ordering};

use gflux_abi::linux::switcher::{EXIT_EVENT, EXIT_EXCEPTION, ThreadState, UserFrame};
use gflux_abi::uos::abi::GATE_INVALID_ARGUMENT;

use super::msr;
use super::percpu::def_percpu;
use crate::entry::frame::{GeneralRegisters, InterruptFrame, ReturnFrame};
use crate::mm::layout::PAGE_SIZE;
use crate::sync::lock::SpinLock;

const FRAME_WORDS: usize = size_of::<UserFrame>() / 8;
const PENDING: usize = offset_of!(ThreadState, pending);
const KERNEL_ENTRY: usize = offset_of!(ThreadState, kernel_entry);

pub(crate) struct AddressWidth(u32);

impl AddressWidth {
    pub(crate) fn active() -> Self {
        let cr4: u64;
        unsafe { asm!("mov {}, cr4", out(reg) cr4, options(nomem, nostack, preserves_flags)) };
        // Canonicality follows the active paging mode, not CPUID's capability.
        Self(if cr4 & (1 << 12) == 0 { 16 } else { 7 })
    }

    pub(crate) fn extend(&self, address: u64) -> u64 {
        ((address << self.0) as i64 >> self.0) as u64
    }

    pub(crate) fn contains(&self, address: u64) -> bool {
        self.extend(address) == address
    }

    pub(crate) fn guest_return(&self, ip: u64, sp: u64, flags: u64) -> ReturnFrame {
        ReturnFrame::guest(self.extend(ip), self.extend(sp), flags)
    }
}

#[derive(Clone, Copy)]
struct StatePage(u64);

impl StatePage {
    fn current() -> Option<Self> {
        let address = crate::cpu::smp::local_state().switcher_page();
        (address != 0).then_some(Self(address))
    }

    fn word(self, offset: usize) -> &'static AtomicU64 {
        // SAFETY: registration pins a page in the supervisor direct map. Each
        // accessed field is a naturally aligned word in that single page.
        unsafe { AtomicU64::from_ptr((self.0 as usize + offset) as *mut u64) }
    }

    fn read(self, offset: usize) -> u64 {
        self.word(offset).load(Ordering::Relaxed)
    }

    fn exit(self, cause: Exit) {
        for (offset, value) in [
            (offset_of!(ThreadState, exit), cause.reason),
            (offset_of!(ThreadState, vector), cause.vector),
            (offset_of!(ThreadState, error_code), cause.error),
            (offset_of!(ThreadState, address), cause.address),
        ] {
            self.word(offset).store(value, Ordering::Relaxed);
        }
    }

    fn save(self, regs: UserFrame, cause: Exit) {
        // UserFrame is repr(C) and consists entirely of u64 words.
        let words = unsafe { transmute::<UserFrame, [u64; FRAME_WORDS]>(regs) };
        for (index, word) in words.into_iter().enumerate() {
            self.word(index * 8).store(word, Ordering::Relaxed);
        }
        self.exit(cause);
    }

    fn frame(self) -> UserFrame {
        let words = core::array::from_fn(|index| self.read(index * 8));
        unsafe { transmute::<[u64; FRAME_WORDS], UserFrame>(words) }
    }
}

/// Register one permanent page in the instance's private RAM, not a guest
/// virtual address that can later be remapped or made read-only.
pub(crate) fn register(address: u64) -> i64 {
    let cpu = crate::cpu::smp::local_state();
    let Some(instance) = crate::instance::current() else {
        return GATE_INVALID_ARGUMENT;
    };
    if cpu.switcher_page() != 0 || !address.is_multiple_of(PAGE_SIZE) {
        return GATE_INVALID_ARGUMENT;
    }
    let Some(pointer) = crate::mm::translation::switcher_page(instance.memory(), address) else {
        return GATE_INVALID_ARGUMENT;
    };
    if !cpu.register_switcher_page(pointer) {
        return GATE_INVALID_ARGUMENT;
    }
    0
}

#[derive(Clone, Copy)]
struct KernelTarget {
    ret: ReturnFrame,
    fsbase: u64,
    gsbase: u64,
}

def_percpu! {
    // Present only while running the application; IF is clear at every change.
    static APPLICATION: Option<KernelTarget> = None;
}
def_percpu! {
    static HALT_LOGGED: bool = false;
}

pub(crate) fn in_app() -> bool {
    APPLICATION.access().with(Option::is_some)
}

fn set_tls(fsbase: u64, gsbase: u64) {
    // SAFETY: both bases were canonicalized; GS is still the host's active GS.
    unsafe {
        asm!("wrfsbase {}", in(reg) fsbase, options(nomem, nostack, preserves_flags));
        msr::write(msr::IA32_KERNEL_GS_BASE, gsbase);
    }
}

pub(crate) struct Exit {
    pub(crate) reason: u64,
    pub(crate) vector: u64,
    pub(crate) error: u64,
    pub(crate) address: u64,
}

impl Exit {
    pub(crate) const fn reason(reason: u64) -> Self {
        Self {
            reason,
            vector: 0,
            error: 0,
            address: 0,
        }
    }
}

/// RUN enters the app with hardware interrupts still masked. A concurrent
/// POST either precedes the pending load or leaves an IPI for the CPL3 return.
pub(crate) fn run(frame: &mut InterruptFrame, width: &AddressWidth) {
    let Some(page) = StatePage::current() else {
        frame.gpr.rax = GATE_INVALID_ARGUMENT as u64;
        return;
    };
    let target = KernelTarget {
        ret: width.guest_return(
            page.read(KERNEL_ENTRY),
            page.read(offset_of!(ThreadState, kernel_sp)),
            0,
        ),
        fsbase: width.extend(page.read(offset_of!(ThreadState, kernel_fsbase))),
        gsbase: width.extend(page.read(offset_of!(ThreadState, kernel_gsbase))),
    };
    let pending = page.word(PENDING).load(Ordering::Acquire);
    let regs = page.frame();
    let fault = if !width.contains(regs.ip) {
        Some(13) // #GP
    } else if !width.contains(regs.sp) {
        Some(12) // #SS
    } else {
        None
    };
    if pending != 0 || fault.is_some() {
        page.exit(if pending != 0 {
            Exit::reason(EXIT_EVENT)
        } else {
            Exit {
                reason: EXIT_EXCEPTION,
                vector: fault.unwrap(),
                error: 0,
                address: 0,
            }
        });
        set_tls(target.fsbase, target.gsbase);
        *frame = InterruptFrame {
            ret: target.ret,
            ..InterruptFrame::default()
        };
        return;
    }
    APPLICATION
        .access()
        .with_mut(|application| *application = Some(target));
    set_tls(width.extend(regs.fsbase), width.extend(regs.gsbase));
    *frame = InterruptFrame {
        gpr: GeneralRegisters::from(&regs),
        ret: ReturnFrame::guest(regs.ip, regs.sp, regs.flags),
    };
}

pub(crate) fn stop_app_for_event(frame: &mut InterruptFrame) {
    if in_app() {
        stop_app(
            &mut frame.gpr,
            &mut frame.ret,
            u64::MAX,
            Exit::reason(EXIT_EVENT),
        );
    }
}

/// Save a stopped app from the supervisor stack and use the private RUN
/// snapshot to resume the guest kernel, without exposing host registers.
pub(crate) fn stop_app(
    gpr: &mut GeneralRegisters,
    ret: &mut ReturnFrame,
    orig_ax: u64,
    cause: Exit,
) {
    let target = APPLICATION.access().with_mut(Option::take).unwrap();
    StatePage::current()
        .unwrap()
        .save(gpr.capture(*ret, orig_ax), cause);
    set_tls(target.fsbase, target.gsbase);
    *gpr = GeneralRegisters::default();
    *ret = target.ret;
}

#[derive(Clone, Copy)]
struct KernelException {
    cookie: u64,
    owner: u64,
    sp: u64,
    flags: u64,
}

// Fault handling may block, migrate, and fault again on the same VM CPU.
// Bound each origin CPU's outstanding records so another instance cannot
// consume its slots. The sequence makes a freed slot's old cookie stale.
const EXCEPTION_SLOTS: usize = 64;
const SLOT_COUNT: u64 = (EXCEPTION_SLOTS * crate::MAX_CPUS) as u64;
static NEXT_EXCEPTION: AtomicU64 = AtomicU64::new(1);
static EXCEPTIONS: [SpinLock<[Option<KernelException>; EXCEPTION_SLOTS]>; crate::MAX_CPUS] =
    [const { SpinLock::new([None; EXCEPTION_SLOTS]) }; crate::MAX_CPUS];

pub(crate) fn kernel_exception(regs: UserFrame, cause: Exit) -> (u64, u64) {
    let Some(page) = StatePage::current() else {
        crate::println!(
            "[gflux-uos] guest exception before switcher registration: vector={} ip={:#x}",
            cause.vector,
            regs.ip
        );
        crate::halt();
    };
    let cpu = crate::cpu::smp::local_state();
    let mut slots = EXCEPTIONS[cpu.id()].lock();
    let Some(index) = slots.iter().position(Option::is_none) else {
        drop(slots);
        crate::println!(
            "[gflux-uos] too many pending guest kernel exceptions on CPU {}",
            cpu.id()
        );
        crate::entry::notify::stop_current_cpu(1);
    };
    let sequence = NEXT_EXCEPTION.fetch_add(1, Ordering::Relaxed);
    let cookie = sequence * SLOT_COUNT + (cpu.id() * EXCEPTION_SLOTS + index) as u64;
    slots[index] = Some(KernelException {
        cookie,
        owner: cpu.owner(),
        sp: regs.sp,
        flags: regs.flags,
    });
    drop(slots);
    page.save(regs, cause);
    (page.read(KERNEL_ENTRY), cookie)
}

/// Consume a live exception of this instance, even after migration. The guest
/// may fix up RIP and GPRs, but never changes the interrupted RSP or RFLAGS.
pub(crate) fn kernel_ret(frame: &mut InterruptFrame, width: &AddressWidth) {
    frame.gpr.rax = GATE_INVALID_ARGUMENT as u64;
    let Some(page) = StatePage::current() else {
        return;
    };
    let cookie = frame.gpr.rdi;
    let slot = (cookie % SLOT_COUNT) as usize;
    let regs = page.frame();
    if !width.contains(regs.ip) {
        return;
    }
    let mut slots = EXCEPTIONS[slot / EXCEPTION_SLOTS].lock();
    let pending = &mut slots[slot % EXCEPTION_SLOTS];
    let Some(record) = *pending else { return };
    if record.cookie != cookie || record.owner != crate::instance::current_owner() {
        return;
    }
    *pending = None;
    drop(slots);
    *frame = InterruptFrame {
        gpr: GeneralRegisters::from(&regs),
        ret: width.guest_return(regs.ip, record.sp, record.flags),
    };
    // Keep the destination CPU's guest kernel TLS, including its per-CPU GS.
}

/// A local timer/IRQ runs on the target CPU and already wakes HLT.
pub(crate) fn post_local(vector: u8) {
    if let Some(page) = StatePage::current() {
        page.word(PENDING)
            .fetch_or(1_u64 << vector, Ordering::AcqRel);
    }
}

/// Publish the bit before kicking the target, independent of its current mode.
pub(crate) fn post_remote(logical: u64, vector: u8) -> bool {
    let Some(target) = crate::entry::notify::notification_target(logical) else {
        return false;
    };
    let local = crate::cpu::smp::local_state();
    let remote = crate::cpu::smp::endpoint(usize::from(target), local.owner());
    let address = remote.switcher_page();
    if address == 0 {
        return false;
    }
    StatePage(address)
        .word(PENDING)
        .fetch_or(1_u64 << vector, Ordering::AcqRel);
    crate::cpu::lapic::LocalApic::current().send_ipi(target, crate::entry::NOTIFY_VECTOR);
    true
}

/// With IF clear, check pending before the atomic STI;HLT pair. A poster that
/// races the check always queues an IPI; a local timer likewise wakes HLT.
pub(crate) fn halt() -> i64 {
    let Some(page) = StatePage::current() else {
        return GATE_INVALID_ARGUMENT;
    };
    if !HALT_LOGGED
        .access()
        .with_mut(|logged| core::mem::replace(logged, true))
    {
        crate::println!(
            "[gflux-uos] guest CPU {} halt: waiting for an event",
            crate::cpu::smp::local_state().id()
        );
    }
    while page.word(PENDING).load(Ordering::Acquire) == 0 {
        unsafe { asm!("sti; hlt; cli", options(nostack)) };
    }
    0
}

const _: () = {
    assert!(size_of::<UserFrame>() == 176);
    assert!(size_of::<ThreadState>() <= PAGE_SIZE as usize);
};
