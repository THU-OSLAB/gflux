//! Private image backing. The GPA of an exported page never changes.
use crate::instance::InstanceMemory;
use crate::mm::elf::{LoadSegment, PF_EXECUTE, PF_WRITE};
use crate::mm::layout::{R3_DIRECT_BASE, physical_pointer};
use crate::mm::paging::{ADDRESS_MASK, HUGE, PRESENT, USER, WRITABLE};
use crate::sync::SpinLock;
use core::arch::asm;
use core::ptr::{copy_nonoverlapping, read_volatile, write_bytes};
use core::sync::atomic::{AtomicU64, Ordering};

pub(crate) const COW: u64 = 1 << 52;
const PAGE: u64 = 4096;

pub(crate) fn deferred(segment: &LoadSegment) -> bool {
    segment.flags & (PF_WRITE | PF_EXECUTE) == PF_WRITE && segment.virtual_address != 0
}

fn mutable_segment(memory: &InstanceMemory, offset: u64) -> Option<&LoadSegment> {
    memory.seed()?.segments.iter().flatten().find(|s| {
        deferred(s)
            && offset >= s.physical_address
            && offset - s.physical_address < ((s.memory_size + PAGE - 1) & !(PAGE - 1))
    })
}

pub(crate) struct ImagePages {
    lock: SpinLock<()>,
    copied: AtomicU64,
}

impl ImagePages {
    pub(crate) const fn new() -> Self {
        Self {
            lock: SpinLock::new(()),
            copied: AtomicU64::new(0),
        }
    }

    pub(crate) fn materialize(&self, memory: &InstanceMemory, address: u64) -> Option<u64> {
        let offset = address.checked_sub(R3_DIRECT_BASE)?;
        let seed = memory.seed()?;
        let segment = mutable_segment(memory, offset)?;
        let page = offset & !(PAGE - 1);
        let target = memory.bias() + page;
        let source = seed.physical(segment) + page - segment.physical_address;
        let _irq = crate::cpu::irq::IrqSave::new();
        let _guard = self.lock.lock_with(crate::mm::shootdown::poll_tlb_request);
        let leaf = unsafe { image_leaf(memory, R3_DIRECT_BASE + page)? };
        let old = leaf.load(Ordering::Acquire);
        if old & PRESENT == 0 {
            return None;
        }
        if old & ADDRESS_MASK == target && old & COW == 0 {
            return Some(target + (offset & (PAGE - 1)));
        }
        if old & ADDRESS_MASK != source || old & COW == 0 || old & WRITABLE != 0 {
            return None;
        }
        unsafe {
            if page - segment.physical_address
                >= (segment.file_size as u64 + PAGE - 1) & !(PAGE - 1)
            {
                write_bytes(physical_pointer::<u8>(target), 0, PAGE as usize);
            } else {
                copy_nonoverlapping(
                    physical_pointer::<u8>(source),
                    physical_pointer::<u8>(target),
                    PAGE as usize,
                );
            }
        }
        // Publish an identical, still read-only private page. Remove every old
        // Seed translation before any CPU can write the new backing.
        let private = private_entry(old, target);
        leaf.store(private, Ordering::Release);
        let owner = crate::instance::current().expect("image fault without owner");
        crate::mm::shootdown::synchronize_tlb(
            owner.cpu_mask(),
            if old & (1 << 8) == 0 {
                crate::mm::tlb::Invalidation::Image {
                    owner: owner.id().raw(),
                    address: R3_DIRECT_BASE + page,
                }
            } else {
                crate::mm::tlb::Invalidation::All {
                    owner: owner.id().raw(),
                }
            },
        );
        leaf.store(private | WRITABLE, Ordering::Release);
        unsafe {
            asm!("invlpg [{}]", in(reg) R3_DIRECT_BASE + page, options(nostack, preserves_flags));
        }
        self.copied.fetch_add(1, Ordering::Relaxed);
        Some(target + (offset & (PAGE - 1)))
    }

    pub(crate) fn copied_pages(&self) -> u64 {
        self.copied.load(Ordering::Relaxed)
    }
}

unsafe fn image_leaf(memory: &InstanceMemory, address: u64) -> Option<&AtomicU64> {
    let mut table = memory.root();
    for shift in [39, 30, 21] {
        if !memory.pt_frame(table) {
            return None;
        }
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        if entry & (PRESENT | USER) != PRESENT | USER || entry & HUGE != 0 {
            return None;
        }
        table = entry & ADDRESS_MASK;
    }
    if !memory.pt_frame(table) {
        return None;
    }
    Some(unsafe { &*physical_pointer::<AtomicU64>(table).add(((address >> 12) & 511) as usize) })
}

pub(crate) fn prepare_range(address: u64, length: u64) -> bool {
    let Some(end) = address.checked_add(length) else {
        return false;
    };
    let Some(instance) = crate::instance::current() else {
        return true;
    };
    let memory = instance.memory();
    let mut page = address & !(PAGE - 1);
    while page < end {
        if page
            .checked_sub(R3_DIRECT_BASE)
            .is_some_and(|offset| mutable_segment(memory, offset).is_some())
            && memory.image_pages().materialize(memory, page).is_none()
        {
            return false;
        }
        page += PAGE;
    }
    true
}

pub(crate) fn seed_virtual(physical: u64) -> Option<u64> {
    let instance = crate::instance::current()?;
    let memory = instance.memory();
    let seed = memory.seed()?;
    for segment in seed.segments[..seed.segment_count].iter().flatten() {
        let start = seed.physical(segment);
        let bytes = (segment.memory_size + PAGE - 1) & !(PAGE - 1);
        if physical >= start && physical - start < bytes {
            let address = R3_DIRECT_BASE + segment.physical_address + physical - start;
            let leaf = unsafe { image_leaf(memory, address)? };
            let entry = leaf.load(Ordering::Acquire);
            if entry & PRESENT != 0 && entry & ADDRESS_MASK == physical & !(PAGE - 1) {
                return Some(address);
            }
            return None;
        }
    }
    None
}

pub(crate) fn resolve_fault(address: u64, error: u64, pkru: u32) -> bool {
    // Ordinary write protection only. Never absorb MPK, instruction-fetch,
    // reserved-bit faults, or an App trying to write kernel image state.
    if !image_write_fault(error, pkru) {
        return false;
    }
    let Some(instance) = crate::instance::current() else {
        return false;
    };
    let memory = instance.memory();
    let Some(_) = memory.image_pages().materialize(memory, address) else {
        return false;
    };
    let Some(leaf) = (unsafe { image_leaf(memory, address) }) else {
        return false;
    };
    if leaf.load(Ordering::Acquire) & WRITABLE == 0 {
        return false;
    }
    unsafe {
        asm!("invlpg [{}]", in(reg) address, options(nostack, preserves_flags));
    }
    true
}

fn private_entry(old: u64, target: u64) -> u64 {
    (old & !(ADDRESS_MASK | COW | WRITABLE)) | target
}

fn image_write_fault(error: u64, pkru: u32) -> bool {
    pkru == crate::cpu::mpk::GFLUX_KERNEL_PKRU && error & !4 == 3
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private_publication_preserves_key_and_execute_permissions() {
        for key in 0..16u64 {
            for nx in [0, 1u64 << 63] {
                for ad in [0, 1 << 5, 1 << 6, (1 << 5) | (1 << 6)] {
                    let old = 0x2000 | PRESENT | USER | COW | nx | ad | (key << 59);
                    let private = private_entry(old, 0x9000);
                    assert_eq!(private & ADDRESS_MASK, 0x9000);
                    assert_eq!(private & (COW | WRITABLE), 0);
                    assert_eq!(private & !ADDRESS_MASK, old & !(ADDRESS_MASK | COW));
                }
            }
        }
    }

    #[test]
    fn image_fault_excludes_app_pkey_fetch_and_reserved_errors() {
        for error in 0..64 {
            assert_eq!(image_write_fault(error, 0), matches!(error, 3 | 7));
            assert!(!image_write_fault(error, crate::cpu::mpk::GFLUX_APP_PKRU));
        }
    }
}
