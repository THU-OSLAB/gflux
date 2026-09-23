//! r0-owned address spaces independent from pinned vCPU execution contexts.

use core::sync::atomic::{AtomicBool, AtomicU8, AtomicU32, AtomicU64, Ordering};

const PAGE_SIZE: u64 = 4096;
const MAX_VCPUS: u8 = u64::BITS as u8;
const SLOT_FREE: u8 = 0;
const SLOT_LIVE: u8 = 1;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct AddressSpaceHandle {
    pub slot: u16,
    pub generation: u32,
}

impl AddressSpaceHandle {
    /// Zero names the kernel-only template; real handles occupy 48 bits and
    /// therefore cannot be mistaken for a negative errno at the service gate.
    pub fn to_raw(self) -> u64 {
        (u64::from(self.generation) << 16) | (u64::from(self.slot) + 1)
    }

    pub fn from_raw(raw: u64) -> Option<Self> {
        if raw >> 48 != 0 || raw & 0xffff == 0 || raw >> 16 == 0 {
            return None;
        }
        Some(Self {
            slot: ((raw & 0xffff) - 1) as u16,
            generation: (raw >> 16) as u32,
        })
    }
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct TlbShootdown {
    pub generation: u64,
    pub targets: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum AddressSpaceError {
    Full,
    InvalidRootFrame,
    InvalidVcpu,
    StaleHandle,
    NotActive,
    Busy,
    ShootdownInProgress,
    InvalidAcknowledgement,
}

pub struct AddressSpaceTable<const SLOTS: usize> {
    slots: [AddressSpaceSlot; SLOTS],
}

impl<const SLOTS: usize> AddressSpaceTable<SLOTS> {
    pub const fn new() -> Self {
        assert!(SLOTS <= u16::MAX as usize);
        Self {
            slots: [const { AddressSpaceSlot::new() }; SLOTS],
        }
    }

    pub fn create(
        &self,
        owner: u64,
        root_frame: u64,
    ) -> Result<AddressSpaceHandle, AddressSpaceError> {
        if root_frame == 0 || !root_frame.is_multiple_of(PAGE_SIZE) {
            return Err(AddressSpaceError::InvalidRootFrame);
        }

        for (index, slot) in self.slots.iter().enumerate() {
            let _guard = slot.lock();
            if slot.state.load(Ordering::Relaxed) != SLOT_FREE {
                continue;
            }

            let Some(generation) = next_generation(&slot.generation) else {
                // Permanently retire exhausted slots rather than resurrecting
                // an old capability after generation wraparound.
                continue;
            };
            slot.owner.store(owner, Ordering::Relaxed);
            slot.root_frame.store(root_frame, Ordering::Relaxed);
            slot.active_vcpus.store(0, Ordering::Relaxed);
            slot.tlb_generation.store(1, Ordering::Relaxed);
            slot.shootdown_pending.store(0, Ordering::Relaxed);
            slot.state.store(SLOT_LIVE, Ordering::Release);
            return Ok(AddressSpaceHandle {
                slot: index as u16,
                generation,
            });
        }
        Err(AddressSpaceError::Full)
    }

    /// Create a distinct address-space object for a fork child. Page-table COW
    /// construction happens before this call and supplies the new root frame.
    pub fn clone_for_fork(
        &self,
        parent: AddressSpaceHandle,
        child_owner: u64,
        child_root_frame: u64,
    ) -> Result<AddressSpaceHandle, AddressSpaceError> {
        self.validate(parent)?;
        self.create(child_owner, child_root_frame)
    }

    /// Bind a handle to a pinned vCPU and return the r0-authorized CR3 frame.
    pub fn activate(&self, handle: AddressSpaceHandle, vcpu: u8) -> Result<u64, AddressSpaceError> {
        let bit = vcpu_bit(vcpu)?;
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        slot.active_vcpus.fetch_or(bit, Ordering::Relaxed);
        Ok(slot.root_frame.load(Ordering::Relaxed))
    }

    pub fn deactivate(
        &self,
        handle: AddressSpaceHandle,
        vcpu: u8,
    ) -> Result<(), AddressSpaceError> {
        let bit = vcpu_bit(vcpu)?;
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        let active = slot.active_vcpus.load(Ordering::Relaxed);
        if active & bit == 0 {
            return Err(AddressSpaceError::NotActive);
        }
        if slot.shootdown_pending.load(Ordering::Relaxed) & bit != 0 {
            return Err(AddressSpaceError::ShootdownInProgress);
        }
        slot.active_vcpus.store(active & !bit, Ordering::Relaxed);
        Ok(())
    }

    pub fn destroy(&self, handle: AddressSpaceHandle) -> Result<(), AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        if slot.active_vcpus.load(Ordering::Relaxed) != 0
            || slot.shootdown_pending.load(Ordering::Relaxed) != 0
        {
            return Err(AddressSpaceError::Busy);
        }

        // Clear authority-bearing metadata before publishing the free slot.
        slot.owner.store(0, Ordering::Relaxed);
        slot.root_frame.store(0, Ordering::Relaxed);
        slot.state.store(SLOT_FREE, Ordering::Release);
        Ok(())
    }

    pub fn active_vcpus(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        Ok(slot.active_vcpus.load(Ordering::Relaxed))
    }

    pub fn owner(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        Ok(slot.owner.load(Ordering::Relaxed))
    }

    pub fn root(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        Ok(slot.root_frame.load(Ordering::Relaxed))
    }

    /// Publish a page-table mutation and return the currently active remote
    /// vCPUs that must observe the new generation before stale entries are safe.
    pub fn page_table_changed(
        &self,
        handle: AddressSpaceHandle,
        origin_vcpu: u8,
    ) -> Result<TlbShootdown, AddressSpaceError> {
        let origin = vcpu_bit(origin_vcpu)?;
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        if slot.shootdown_pending.load(Ordering::Relaxed) != 0 {
            return Err(AddressSpaceError::ShootdownInProgress);
        }
        let generation = next_tlb_generation(&slot.tlb_generation);
        let targets = slot.active_vcpus.load(Ordering::Relaxed) & !origin;
        slot.shootdown_pending.store(targets, Ordering::Relaxed);
        Ok(TlbShootdown {
            generation,
            targets,
        })
    }

    pub fn tlb_generation(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        Ok(slot.tlb_generation.load(Ordering::Relaxed))
    }

    /// Acknowledge that one target vCPU has invalidated this exact generation.
    /// Returns true only after every target in the snapshot has acknowledged.
    pub fn acknowledge_tlb(
        &self,
        handle: AddressSpaceHandle,
        vcpu: u8,
        generation: u64,
    ) -> Result<bool, AddressSpaceError> {
        let bit = vcpu_bit(vcpu)?;
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        let pending = slot.shootdown_pending.load(Ordering::Relaxed);
        if slot.tlb_generation.load(Ordering::Relaxed) != generation || pending & bit == 0 {
            return Err(AddressSpaceError::InvalidAcknowledgement);
        }
        let remaining = pending & !bit;
        slot.shootdown_pending.store(remaining, Ordering::Relaxed);
        Ok(remaining == 0)
    }

    pub fn shootdown_pending(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)?;
        Ok(slot.shootdown_pending.load(Ordering::Relaxed))
    }

    fn validate(&self, handle: AddressSpaceHandle) -> Result<(), AddressSpaceError> {
        let slot = self.slot(handle)?;
        let _guard = slot.lock();
        validate_locked(slot, handle)
    }

    fn slot(&self, handle: AddressSpaceHandle) -> Result<&AddressSpaceSlot, AddressSpaceError> {
        self.slots
            .get(usize::from(handle.slot))
            .ok_or(AddressSpaceError::StaleHandle)
    }
}

impl<const SLOTS: usize> Default for AddressSpaceTable<SLOTS> {
    fn default() -> Self {
        Self::new()
    }
}

struct AddressSpaceSlot {
    locked: AtomicBool,
    state: AtomicU8,
    generation: AtomicU32,
    owner: AtomicU64,
    root_frame: AtomicU64,
    active_vcpus: AtomicU64,
    tlb_generation: AtomicU64,
    shootdown_pending: AtomicU64,
}

impl AddressSpaceSlot {
    const fn new() -> Self {
        Self {
            locked: AtomicBool::new(false),
            state: AtomicU8::new(SLOT_FREE),
            generation: AtomicU32::new(0),
            owner: AtomicU64::new(0),
            root_frame: AtomicU64::new(0),
            active_vcpus: AtomicU64::new(0),
            tlb_generation: AtomicU64::new(0),
            shootdown_pending: AtomicU64::new(0),
        }
    }

    fn lock(&self) -> SlotGuard<'_> {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            core::hint::spin_loop();
        }
        SlotGuard(&self.locked)
    }
}

struct SlotGuard<'a>(&'a AtomicBool);

impl Drop for SlotGuard<'_> {
    fn drop(&mut self) {
        self.0.store(false, Ordering::Release);
    }
}

fn validate_locked(
    slot: &AddressSpaceSlot,
    handle: AddressSpaceHandle,
) -> Result<(), AddressSpaceError> {
    if slot.state.load(Ordering::Acquire) != SLOT_LIVE
        || slot.generation.load(Ordering::Relaxed) != handle.generation
    {
        Err(AddressSpaceError::StaleHandle)
    } else {
        Ok(())
    }
}

fn next_generation(generation: &AtomicU32) -> Option<u32> {
    let next = generation.load(Ordering::Relaxed).checked_add(1)?;
    generation.store(next, Ordering::Relaxed);
    Some(next)
}

fn next_tlb_generation(generation: &AtomicU64) -> u64 {
    // A cached inactive PCID may retain any earlier generation indefinitely.
    // Never wrap back to a value that could falsely validate that old tag.
    let next = generation
        .load(Ordering::Relaxed)
        .checked_add(1)
        .expect("address-space TLB generation exhausted");
    generation.store(next, Ordering::Relaxed);
    next
}

fn vcpu_bit(vcpu: u8) -> Result<u64, AddressSpaceError> {
    if vcpu >= MAX_VCPUS {
        Err(AddressSpaceError::InvalidVcpu)
    } else {
        Ok(1_u64 << vcpu)
    }
}

#[cfg(test)]
mod tests {
    extern crate std;

    use super::*;
    use std::sync::{Arc, Barrier};
    use std::thread;

    const OWNER: u64 = 11;
    const ROOT: u64 = 0x20_0000;

    #[test]
    fn gate_handles_have_canonical_encoding_and_never_wrap() {
        let handle = AddressSpaceHandle {
            slot: 12,
            generation: 42,
        };
        assert_eq!(AddressSpaceHandle::from_raw(handle.to_raw()), Some(handle));
        for raw in [0, 1, 1 << 16, 1 << 48, u64::MAX] {
            assert_eq!(AddressSpaceHandle::from_raw(raw), None);
        }
        let table = AddressSpaceTable::<1>::new();
        table.slots[0]
            .generation
            .store(u32::MAX - 1, Ordering::Relaxed);
        let last = table.create(OWNER, ROOT).unwrap();
        table.destroy(last).unwrap();
        assert_eq!(table.create(OWNER, ROOT), Err(AddressSpaceError::Full));
        assert_eq!(table.activate(last, 0), Err(AddressSpaceError::StaleHandle));
    }

    #[test]
    fn active_vcpus_are_independent_from_address_space_identity() {
        let table = AddressSpaceTable::<2>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        assert_eq!(table.activate(handle, 2).unwrap(), ROOT);
        assert_eq!(table.activate(handle, 5).unwrap(), ROOT);
        assert_eq!(table.active_vcpus(handle).unwrap(), (1 << 2) | (1 << 5));
        table.deactivate(handle, 2).unwrap();
        assert_eq!(table.active_vcpus(handle).unwrap(), 1 << 5);
    }

    #[test]
    fn refuses_to_destroy_active_address_space() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        table.activate(handle, 0).unwrap();
        assert_eq!(table.destroy(handle), Err(AddressSpaceError::Busy));
        table.deactivate(handle, 0).unwrap();
        assert_eq!(table.destroy(handle), Ok(()));
    }

    #[test]
    fn generation_rejects_stale_handle_after_slot_reuse() {
        let table = AddressSpaceTable::<1>::new();
        let stale = table.create(OWNER, ROOT).unwrap();
        table.destroy(stale).unwrap();
        let current = table.create(OWNER + 1, ROOT + PAGE_SIZE).unwrap();
        assert_ne!(stale.generation, current.generation);
        assert_eq!(
            table.activate(stale, 0),
            Err(AddressSpaceError::StaleHandle)
        );
        assert_eq!(table.owner(current), Ok(OWNER + 1));
    }

    #[test]
    fn fork_child_has_distinct_identity_and_root() {
        let table = AddressSpaceTable::<2>::new();
        let parent = table.create(OWNER, ROOT).unwrap();
        let child = table
            .clone_for_fork(parent, OWNER + 1, ROOT + PAGE_SIZE)
            .unwrap();
        assert_ne!(parent, child);
        assert_eq!(table.activate(parent, 0), Ok(ROOT));
        assert_eq!(table.activate(child, 1), Ok(ROOT + PAGE_SIZE));
    }

    #[test]
    fn validates_root_alignment_and_vcpu_range() {
        let table = AddressSpaceTable::<1>::new();
        assert_eq!(
            table.create(OWNER, ROOT + 1),
            Err(AddressSpaceError::InvalidRootFrame)
        );
        let handle = table.create(OWNER, ROOT).unwrap();
        assert_eq!(
            table.activate(handle, MAX_VCPUS),
            Err(AddressSpaceError::InvalidVcpu)
        );
    }

    #[test]
    fn concurrent_activations_block_destroy_until_all_vcpus_leave() {
        const WORKERS: usize = 8;
        let table = Arc::new(AddressSpaceTable::<1>::new());
        let handle = table.create(OWNER, ROOT).unwrap();
        let all_active = Arc::new(Barrier::new(WORKERS + 1));
        let may_leave = Arc::new(Barrier::new(WORKERS + 1));

        let mut workers = std::vec::Vec::new();
        for vcpu in 0..WORKERS {
            let table = Arc::clone(&table);
            let all_active = Arc::clone(&all_active);
            let may_leave = Arc::clone(&may_leave);
            workers.push(thread::spawn(move || {
                table.activate(handle, vcpu as u8).unwrap();
                all_active.wait();
                may_leave.wait();
                table.deactivate(handle, vcpu as u8).unwrap();
            }));
        }

        all_active.wait();
        assert_eq!(table.destroy(handle), Err(AddressSpaceError::Busy));
        may_leave.wait();
        for worker in workers {
            worker.join().unwrap();
        }
        assert_eq!(table.destroy(handle), Ok(()));
    }

    #[test]
    fn page_table_change_targets_other_active_vcpus() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        table.activate(handle, 1).unwrap();
        table.activate(handle, 3).unwrap();
        table.activate(handle, 5).unwrap();

        let first = table.page_table_changed(handle, 3).unwrap();
        assert_eq!(first.generation, 2);
        assert_eq!(first.targets, (1 << 1) | (1 << 5));
        assert_eq!(
            table.page_table_changed(handle, 1),
            Err(AddressSpaceError::ShootdownInProgress)
        );
        assert_eq!(
            table.acknowledge_tlb(handle, 1, first.generation + 1),
            Err(AddressSpaceError::InvalidAcknowledgement)
        );
        assert_eq!(
            table.acknowledge_tlb(handle, 1, first.generation),
            Ok(false)
        );
        assert_eq!(table.shootdown_pending(handle), Ok(1 << 5));
        assert_eq!(
            table.deactivate(handle, 5),
            Err(AddressSpaceError::ShootdownInProgress)
        );
        assert_eq!(table.acknowledge_tlb(handle, 5, first.generation), Ok(true));
        assert_eq!(table.shootdown_pending(handle), Ok(0));

        let second = table.page_table_changed(handle, 1).unwrap();
        assert_eq!(second.generation, 3);
        assert_eq!(second.targets, (1 << 3) | (1 << 5));
        assert_eq!(table.tlb_generation(handle), Ok(3));
    }
}
