//! Device interrupt routes, separate from SMP/notification mechanics.
//! Slots keep a fixed (BDF, table entry) identity until VM teardown. Unbinding
//! never recycles a hardware vector for a different device: a delayed MSI is
//! only a spurious hint to drain the same device, not a new owner's interrupt.
use crate::io::irq_routes::{
    CONTROL_OFFSET, ENTRY_BYTES, HARD_VECTOR, MASKED, REGISTER_BYTES, SLOTS, message, write_allowed,
};
use crate::io::pci_config::{EINVAL, EPERM};
use crate::sync::lock::SpinLock;
use core::ptr::{read_volatile, write_volatile};
use core::sync::atomic::{AtomicU8, Ordering};
use gflux_abi::uos::{notify::NOTIFY_DEVICE_BASE, syscall::Syscall};

const NONE: u8 = u8::MAX;
#[derive(Clone, Copy)]
struct Route {
    identity: Option<(u8, u16)>,
    table: u64,
}
// The IRQ handler only reads TARGETS; route metadata remains under this lock.
static ROUTES: SpinLock<[Route; SLOTS]> = SpinLock::new(
    [Route {
        identity: None,
        table: 0,
    }; SLOTS],
);
static TARGETS: [AtomicU8; SLOTS] = [const { AtomicU8::new(NONE) }; SLOTS];
static OWNERS: [AtomicU8; SLOTS] = [const { AtomicU8::new(0) }; SLOTS];

fn read(address: u64) -> u32 {
    unsafe { read_volatile(crate::mm::layout::physical_pointer(address)) }
}

fn write(address: u64, value: u32) {
    unsafe {
        write_volatile(crate::mm::layout::physical_pointer(address), value);
    }
    let _ = read(address); // Complete posted writes before changing route state.
}

pub fn syscall(operation: Syscall, first: u64, second: u64, value: u64, logical: u64) -> i64 {
    // Non-table mlx5 initialization registers use the same unmapped-cookie
    // transport. Dataplane register pages still have direct MMIO grants.
    if matches!(operation, Syscall::MsixRead | Syscall::MsixWrite) {
        let width = if second == 0 { 4 } else { second };
        if width <= 4 && crate::io::pci::mlx5_control_register(first, width as usize) {
            let pointer = crate::mm::layout::physical_pointer::<u8>(first);
            let load = || unsafe {
                match width {
                    1 => u32::from(read_volatile(pointer)),
                    2 => u32::from(read_volatile(pointer.cast::<u16>())),
                    _ => read_volatile(pointer.cast::<u32>()),
                }
            };
            if operation == Syscall::MsixRead {
                return i64::from(load());
            }
            let mask = u64::from(u32::MAX) >> (32 - width * 8);
            if value > mask {
                return EINVAL;
            }
            unsafe {
                match width {
                    1 => write_volatile(pointer, value as u8),
                    2 => write_volatile(pointer.cast::<u16>(), value as u16),
                    _ => write_volatile(pointer.cast::<u32>(), value as u32),
                }
            };
            let _ = load();
            return 0;
        }
        // Table access retains its original DWORD-only protocol.
        if width != 4 {
            return EINVAL;
        }
    }
    let mut routes = ROUTES.lock_with(crate::mm::shootdown::poll_tlb_request);
    match operation {
        Syscall::IrqBind => {
            // Validate before hardware or route state changes, even in a
            // trusted build. A failed copy must never consume a route slot.
            if !crate::mm::translation::user_range(value, 12, true, false) {
                return EINVAL;
            }
            let Some(layout) = crate::io::pci::msix_layout(first) else {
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
            let Some(cpu) = crate::entry::notify::notification_target(logical) else {
                return EINVAL;
            };
            // Bind describes the complete desired route. Repeating it updates
            // affinity while retaining the (BDF, entry) hardware vector identity.
            let msg = message(cpu, slot);
            let bytes =
                unsafe { core::slice::from_raw_parts(msg.as_ptr().cast(), size_of_val(&msg)) };
            if !unsafe { crate::mm::translation::copy_to_kernel_buffer(value, bytes) } {
                return EINVAL;
            }
            let table = layout.table + second * ENTRY_BYTES;
            let previous = TARGETS[slot].load(Ordering::Acquire);
            if previous != cpu {
                let control = if previous == NONE {
                    MASKED
                } else {
                    read(table + CONTROL_OFFSET)
                };
                write(table + CONTROL_OFFSET, MASKED);
                for (index, word) in msg.into_iter().enumerate() {
                    write(table + index as u64 * REGISTER_BYTES, word);
                }
                routes[slot] = Route {
                    identity: Some(identity),
                    table,
                };
                OWNERS[slot].store(
                    crate::entry::notify::syscall_state().owner() as u8,
                    Ordering::Relaxed,
                );
                TARGETS[slot].store(cpu, Ordering::Release);
                write(table + CONTROL_OFFSET, control & MASKED);
            }
            slot as i64
        }
        Syscall::IrqUnbind => {
            let slot = first as usize;
            if first >= SLOTS as u64 || TARGETS[slot].load(Ordering::Acquire) == NONE {
                return EINVAL;
            }
            if !routes[slot]
                .identity
                .is_some_and(|(bdf, _)| crate::instance::pci_allowed(u64::from(bdf)))
            {
                return EPERM;
            }
            write(routes[slot].table + CONTROL_OFFSET, MASKED);
            TARGETS[slot].store(NONE, Ordering::Release);
            0
        }
        Syscall::MsixRead | Syscall::MsixWrite => {
            if !first.is_multiple_of(REGISTER_BYTES) || value > u32::MAX as u64 {
                return EINVAL;
            }
            let Some((bdf, layout)) = crate::io::pci::msix_address(first, REGISTER_BYTES) else {
                return EPERM;
            };
            if operation == Syscall::MsixRead {
                return i64::from(read(first));
            }
            let entry = ((first - layout.table) / ENTRY_BYTES) as u16;
            let table = layout.table + u64::from(entry) * ENTRY_BYTES;
            let field = ((first - table) / REGISTER_BYTES) as usize;
            let slot = routes.iter().position(|r| r.identity == Some((bdf, entry)));
            let expected = slot
                .filter(|&s| TARGETS[s].load(Ordering::Acquire) != NONE)
                .map(|s| message(TARGETS[s].load(Ordering::Acquire), s));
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

pub fn interrupt(vector: u8, frame: &mut crate::entry::frame::InterruptFrame) {
    let slot = usize::from(vector - HARD_VECTOR);
    let target = TARGETS[slot].load(Ordering::Acquire);
    let owner = u64::from(OWNERS[slot].load(Ordering::Relaxed));
    crate::cpu::lapic::LocalApic::current().eoi();
    if target != NONE {
        let notification = NOTIFY_DEVICE_BASE + slot as u8;
        if usize::from(target) == crate::cpu::smp::local_state().id() {
            crate::entry::notify::handle_local_device_notification(frame, owner, notification);
        } else {
            // A delayed MSI may reach the old destination after a queue was
            // rebound. Forward that control race directly to the new VM CPU.
            let _ = crate::entry::notify::post_endpoint_notification(owner, target, notification);
        }
    }
}
