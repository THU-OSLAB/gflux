//! Device interrupt routes, separate from SMP/notification mechanics.
//! Slots keep a fixed (BDF, table entry) identity until VM teardown. Unbinding
//! never recycles a hardware vector for a different device: a delayed MSI is
//! only a spurious hint to drain the same device, not a new owner's interrupt.
use core::cell::UnsafeCell;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicU8, Ordering};
use gflux_r0::abi::*;
use gflux_r0::device_irq::{
    CONTROL_OFFSET, ENTRY_BYTES, HARD_VECTOR, MASKED, REGISTER_BYTES, SLOTS, message, write_allowed,
};
use gflux_r0::pci::{EINVAL, EPERM};

const NONE: u8 = u8::MAX;
#[derive(Clone, Copy)]
struct Route {
    identity: Option<(u8, u16)>,
    table: u64,
}
struct Routes(UnsafeCell<[Route; SLOTS]>);
unsafe impl Sync for Routes {} // Only accessed under LOCK, never by the IRQ handler.
static ROUTES: Routes = Routes(UnsafeCell::new(
    [Route {
        identity: None,
        table: 0,
    }; SLOTS],
));
static TARGETS: [AtomicU8; SLOTS] = [const { AtomicU8::new(NONE) }; SLOTS];
static DESTINATION: AtomicU8 = AtomicU8::new(NONE);
static LOCK: AtomicBool = AtomicBool::new(false);
struct Guard;
impl Guard {
    fn lock() -> Self {
        while LOCK
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            crate::smp::poll_tlb_request();
            core::hint::spin_loop();
        }
        Self
    }
}
impl Drop for Guard {
    fn drop(&mut self) {
        LOCK.store(false, Ordering::Release);
    }
}

pub fn initialize() {
    DESTINATION.store(crate::lapic::LocalApic::current().id(), Ordering::Release);
}

fn read(address: u64) -> u32 {
    unsafe { read_volatile(gflux_r0::layout::physical_pointer(address)) }
}
fn write(address: u64, value: u32) {
    unsafe {
        write_volatile(gflux_r0::layout::physical_pointer(address), value);
    }
    let _ = read(address); // Complete posted writes before changing route state.
}

pub fn service(operation: u64, first: u64, second: u64, value: u64, cpu: u8) -> i64 {
    if operation == SERVICE_MSIX_CHECK {
        return if crate::pci::msix_address(first, second).is_some() {
            0
        } else {
            EPERM
        };
    }
    let _guard = Guard::lock();
    let routes = unsafe { &mut *ROUTES.0.get() };
    match operation {
        SERVICE_IRQ_BIND => {
            let Some(layout) = crate::pci::msix_layout(first) else {
                return EPERM;
            };
            if second >= u64::from(layout.entries) {
                return EINVAL;
            }
            let identity = (first as u8, second as u16);
            let slot = routes
                .iter()
                .position(|r| r.identity == Some(identity))
                .or_else(|| routes.iter().position(|r| r.identity.is_none()));
            let Some(slot) = slot else {
                return -28;
            };
            if TARGETS[slot].load(Ordering::Acquire) != NONE {
                return -16;
            }
            let table = layout.table + second * ENTRY_BYTES;
            write(table + CONTROL_OFFSET, MASKED);
            routes[slot] = Route {
                identity: Some(identity),
                table,
            };
            TARGETS[slot].store(cpu, Ordering::Release);
            slot as i64
        }
        SERVICE_IRQ_UNBIND | SERVICE_IRQ_MESSAGE => {
            let slot = first as usize;
            if first >= SLOTS as u64 || TARGETS[slot].load(Ordering::Acquire) == NONE {
                return EINVAL;
            }
            if operation == SERVICE_IRQ_UNBIND {
                write(routes[slot].table + CONTROL_OFFSET, MASKED);
                TARGETS[slot].store(NONE, Ordering::Release);
                0
            } else if second < 3 {
                i64::from(message(DESTINATION.load(Ordering::Acquire), slot)[second as usize])
            } else {
                EINVAL
            }
        }
        SERVICE_MSIX_READ | SERVICE_MSIX_WRITE => {
            if !first.is_multiple_of(REGISTER_BYTES) || value > u32::MAX as u64 {
                return EINVAL;
            }
            let Some((bdf, layout)) = crate::pci::msix_address(first, REGISTER_BYTES) else {
                return EPERM;
            };
            if operation == SERVICE_MSIX_READ {
                return i64::from(read(first));
            }
            let entry = ((first - layout.table) / ENTRY_BYTES) as u16;
            let table = layout.table + u64::from(entry) * ENTRY_BYTES;
            let field = ((first - table) / REGISTER_BYTES) as usize;
            let slot = routes.iter().position(|r| r.identity == Some((bdf, entry)));
            let expected = slot
                .filter(|&s| TARGETS[s].load(Ordering::Acquire) != NONE)
                .map(|s| message(DESTINATION.load(Ordering::Acquire), s));
            let current = core::array::from_fn(|index| read(table + index as u64 * REGISTER_BYTES));
            if !write_allowed(current, field, value as u32, expected) {
                return EPERM;
            }
            write(first, value as u32);
            0
        }
        _ => EINVAL,
    }
}

pub fn handles(vector: u8) -> bool {
    (HARD_VECTOR..HARD_VECTOR + SLOTS as u8).contains(&vector)
}

pub fn interrupt(vector: u8) {
    let slot = usize::from(vector - HARD_VECTOR);
    let target = TARGETS[slot].load(Ordering::Acquire);
    crate::lapic::LocalApic::current().eoi();
    if target != NONE {
        let _ = crate::smp::post_linux_notification(target, DEVICE_SOFT_VECTOR + slot as u8);
    }
}
