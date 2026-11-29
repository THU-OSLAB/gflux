//! host-owned address spaces independent from pinned host_cpu execution contexts.

use crate::sync::lock::{CacheAligned, SpinLock, SpinLockGuard};

const PAGE_SIZE: u64 = 4096;
const MAX_HOST_CPUS: u8 = u64::BITS as u8;
const SLOT_FREE: u8 = 0;
const SLOT_LIVE: u8 = 1;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct AddressSpaceHandle {
    pub slot: u16,
    pub generation: u32,
}

impl AddressSpaceHandle {
    /// Zero names the kernel-only template; real handles occupy 48 bits and
    /// therefore cannot be mistaken for a negative errno at the host syscall gate.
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
    pub active: u64,
    pub targets: u64,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum AddressSpaceError {
    Full,
    InvalidRootFrame,
    InvalidCpu,
    StaleHandle,
    PermissionDenied,
    NotActive,
    Busy,
    ShootdownInProgress,
    InvalidAcknowledgement,
}

pub struct AddressSpaceTable<const SLOTS: usize> {
    slots: [AddressSpaceSlot; SLOTS],
}

/// A short metadata transaction, never held while waiting for hardware ACKs.
/// Raw slot fields do not escape. The caller still owns the outer lifetime
/// lock spanning root use and the completed hardware invalidation.
pub struct AuthorizedAddressSpace<'a> {
    data: SpinLockGuard<'a, SlotData>,
}

impl AuthorizedAddressSpace<'_> {
    pub fn root(&self) -> u64 {
        self.data.root_frame
    }

    /// Publish residency and snapshot the root/generation under the same
    /// authorization transaction. The outer lifetime lock spans CR3 use.
    pub fn activate(&mut self, host_cpu: u8) -> Result<(u64, u64), AddressSpaceError> {
        self.data.active_host_cpus |= host_cpu_bit(host_cpu)?;
        Ok((self.data.root_frame, self.data.tlb_generation))
    }

    pub fn page_table_changed(
        &mut self,
        origin_host_cpu: u8,
    ) -> Result<TlbShootdown, AddressSpaceError> {
        self.data.page_table_changed(origin_host_cpu)
    }
}

impl<const SLOTS: usize> AddressSpaceTable<SLOTS> {
    pub const fn new() -> Self {
        assert!(SLOTS <= u16::MAX as usize);
        Self {
            slots: [const { AddressSpaceSlot::new() }; SLOTS],
        }
    }

    /// Initialize a table in an aligned, supervisor-only physical reserve
    /// without constructing the whole table on a small boot stack.
    ///
    /// # Safety
    /// `pointer` must be aligned, writable, valid for `size_of::<Self>()`
    /// bytes, and inaccessible to all other CPUs until this call completes.
    pub unsafe fn initialize_at(pointer: *mut Self) {
        assert!(SLOTS <= u16::MAX as usize);
        let slots = unsafe { core::ptr::addr_of_mut!((*pointer).slots) }.cast::<AddressSpaceSlot>();
        for index in 0..SLOTS {
            unsafe { slots.add(index).write(AddressSpaceSlot::new()) };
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
            let mut data = slot.lock();
            if data.state != SLOT_FREE {
                continue;
            }

            let Some(generation) = next_generation(&mut data.generation) else {
                // Permanently retire exhausted slots rather than resurrecting
                // an old capability after generation wraparound.
                continue;
            };
            data.owner = owner;
            data.root_frame = root_frame;
            data.active_host_cpus = 0;
            data.tlb_generation = 1;
            data.shootdown_pending = 0;
            data.state = SLOT_LIVE;
            return Ok(AddressSpaceHandle {
                slot: index as u16,
                generation,
            });
        }
        Err(AddressSpaceError::Full)
    }

    pub fn deactivate(
        &self,
        handle: AddressSpaceHandle,
        host_cpu: u8,
    ) -> Result<(), AddressSpaceError> {
        let bit = host_cpu_bit(host_cpu)?;
        let slot = self.slot(handle)?;
        let mut data = slot.lock();
        validate_locked(&data, handle)?;
        let active = data.active_host_cpus;
        if active & bit == 0 {
            return Err(AddressSpaceError::NotActive);
        }
        if data.shootdown_pending & bit != 0 {
            return Err(AddressSpaceError::ShootdownInProgress);
        }
        data.active_host_cpus = active & !bit;
        Ok(())
    }

    pub fn destroy(&self, handle: AddressSpaceHandle) -> Result<(), AddressSpaceError> {
        let slot = self.slot(handle)?;
        let mut data = slot.lock();
        validate_locked(&data, handle)?;
        if data.active_host_cpus != 0 || data.shootdown_pending != 0 {
            return Err(AddressSpaceError::Busy);
        }

        // Clear authority-bearing metadata before publishing the free slot.
        data.owner = 0;
        data.root_frame = 0;
        data.state = SLOT_FREE;
        Ok(())
    }

    pub fn owner(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let data = slot.lock();
        validate_locked(&data, handle)?;
        Ok(data.owner)
    }

    pub fn authorize(
        &self,
        handle: AddressSpaceHandle,
        owner: u64,
    ) -> Result<AuthorizedAddressSpace<'_>, AddressSpaceError> {
        let data = self.slot(handle)?.lock();
        validate_locked(&data, handle)?;
        if owner == 0 || data.owner != owner {
            return Err(AddressSpaceError::PermissionDenied);
        }
        Ok(AuthorizedAddressSpace { data })
    }

    pub fn root(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
        let slot = self.slot(handle)?;
        let data = slot.lock();
        validate_locked(&data, handle)?;
        Ok(data.root_frame)
    }

    /// Acknowledge that one target host_cpu has invalidated this exact generation.
    /// Returns true only after every target in the snapshot has acknowledged.
    pub fn acknowledge_tlb(
        &self,
        handle: AddressSpaceHandle,
        host_cpu: u8,
        generation: u64,
    ) -> Result<bool, AddressSpaceError> {
        let bit = host_cpu_bit(host_cpu)?;
        let slot = self.slot(handle)?;
        let mut data = slot.lock();
        validate_locked(&data, handle)?;
        let pending = data.shootdown_pending;
        if data.tlb_generation != generation || pending & bit == 0 {
            return Err(AddressSpaceError::InvalidAcknowledgement);
        }
        let remaining = pending & !bit;
        data.shootdown_pending = remaining;
        Ok(remaining == 0)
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

// Slots are independently owned by different address spaces; the aligned
// wrapper keeps distinct slot locks off one cache line.
#[repr(transparent)]
struct AddressSpaceSlot(CacheAligned<SpinLock<SlotData>>);

// The lock is the sole synchronization boundary for these fields. No raw
// reference to SlotData escapes the private guard.
struct SlotData {
    state: u8,
    generation: u32,
    owner: u64,
    root_frame: u64,
    active_host_cpus: u64,
    tlb_generation: u64,
    shootdown_pending: u64,
}

impl SlotData {
    fn page_table_changed(
        &mut self,
        origin_host_cpu: u8,
    ) -> Result<TlbShootdown, AddressSpaceError> {
        let origin = host_cpu_bit(origin_host_cpu)?;
        if self.shootdown_pending != 0 {
            return Err(AddressSpaceError::ShootdownInProgress);
        }
        let generation = next_tlb_generation(&mut self.tlb_generation);
        let active = self.active_host_cpus;
        let targets = active & !origin;
        self.shootdown_pending = targets;
        Ok(TlbShootdown {
            generation,
            active,
            targets,
        })
    }
}

const _: () = assert!(size_of::<AddressSpaceSlot>() == 64);
const _: () = assert!(align_of::<AddressSpaceSlot>() == 64);

impl AddressSpaceSlot {
    const fn new() -> Self {
        Self(CacheAligned::new(SpinLock::new(SlotData {
            state: SLOT_FREE,
            generation: 0,
            owner: 0,
            root_frame: 0,
            active_host_cpus: 0,
            tlb_generation: 0,
            shootdown_pending: 0,
        })))
    }

    fn lock(&self) -> SpinLockGuard<'_, SlotData> {
        self.0.lock()
    }
}

fn validate_locked(slot: &SlotData, handle: AddressSpaceHandle) -> Result<(), AddressSpaceError> {
    if slot.state != SLOT_LIVE || slot.generation != handle.generation {
        Err(AddressSpaceError::StaleHandle)
    } else {
        Ok(())
    }
}

fn next_generation(generation: &mut u32) -> Option<u32> {
    let next = generation.checked_add(1)?;
    *generation = next;
    Some(next)
}

fn next_tlb_generation(generation: &mut u64) -> u64 {
    // A cached inactive PCID may retain any earlier generation indefinitely.
    // Never wrap back to a value that could falsely validate that old tag.
    let next = generation
        .checked_add(1)
        .expect("address-space TLB generation exhausted");
    *generation = next;
    next
}

fn host_cpu_bit(host_cpu: u8) -> Result<u64, AddressSpaceError> {
    if host_cpu >= MAX_HOST_CPUS {
        Err(AddressSpaceError::InvalidCpu)
    } else {
        Ok(1_u64 << host_cpu)
    }
}

#[cfg(test)]
mod tests {

    // Helpers for the host model tests, absent from the host runtime API.
    impl<const SLOTS: usize> AddressSpaceTable<SLOTS> {
        /// Bind a handle to a pinned host_cpu and return the host-authorized CR3 frame.
        pub fn activate(
            &self,
            handle: AddressSpaceHandle,
            host_cpu: u8,
        ) -> Result<u64, AddressSpaceError> {
            let bit = host_cpu_bit(host_cpu)?;
            let slot = self.slot(handle)?;
            let mut data = slot.lock();
            validate_locked(&data, handle)?;
            // The slot lock already serializes writers. A locked RMW here adds
            // a full cache-coherence round trip without protecting new state.
            data.active_host_cpus |= bit;
            Ok(data.root_frame)
        }

        /// Publish a page-table mutation and return the currently active remote
        /// host_cpus that must observe the new generation before stale entries are safe.
        pub fn page_table_changed(
            &self,
            handle: AddressSpaceHandle,
            origin_host_cpu: u8,
        ) -> Result<TlbShootdown, AddressSpaceError> {
            let slot = self.slot(handle)?;
            let mut data = slot.lock();
            validate_locked(&data, handle)?;
            data.page_table_changed(origin_host_cpu)
        }

        pub fn shootdown_pending(
            &self,
            handle: AddressSpaceHandle,
        ) -> Result<u64, AddressSpaceError> {
            let slot = self.slot(handle)?;
            let data = slot.lock();
            validate_locked(&data, handle)?;
            Ok(data.shootdown_pending)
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

        pub fn active_host_cpus(
            &self,
            handle: AddressSpaceHandle,
        ) -> Result<u64, AddressSpaceError> {
            let slot = self.slot(handle)?;
            let data = slot.lock();
            validate_locked(&data, handle)?;
            Ok(data.active_host_cpus)
        }

        pub fn tlb_generation(&self, handle: AddressSpaceHandle) -> Result<u64, AddressSpaceError> {
            let slot = self.slot(handle)?;
            let data = slot.lock();
            validate_locked(&data, handle)?;
            Ok(data.tlb_generation)
        }

        fn validate(&self, handle: AddressSpaceHandle) -> Result<(), AddressSpaceError> {
            let slot = self.slot(handle)?;
            let data = slot.lock();
            validate_locked(&data, handle)
        }
    }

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
        table.slots[0].lock().generation = u32::MAX - 1;
        let last = table.create(OWNER, ROOT).unwrap();
        table.destroy(last).unwrap();
        assert_eq!(table.create(OWNER, ROOT), Err(AddressSpaceError::Full));
        assert_eq!(table.activate(last, 0), Err(AddressSpaceError::StaleHandle));
    }

    #[test]
    fn active_host_cpus_are_independent_from_address_space_identity() {
        let table = AddressSpaceTable::<2>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        assert_eq!(table.activate(handle, 2).unwrap(), ROOT);
        assert_eq!(table.activate(handle, 5).unwrap(), ROOT);
        assert_eq!(table.active_host_cpus(handle).unwrap(), (1 << 2) | (1 << 5));
        table.deactivate(handle, 2).unwrap();
        assert_eq!(table.active_host_cpus(handle).unwrap(), 1 << 5);
    }

    #[test]
    fn authorized_activation_rejects_wrong_owner_and_stale_lifetime() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        assert!(matches!(
            table.authorize(handle, OWNER + 1),
            Err(AddressSpaceError::PermissionDenied)
        ));
        {
            let mut authority = table.authorize(handle, OWNER).unwrap();
            assert_eq!(authority.activate(64), Err(AddressSpaceError::InvalidCpu));
        }
        assert_eq!(table.active_host_cpus(handle).unwrap(), 0);
        let generation = table.page_table_changed(handle, 0).unwrap().generation;
        {
            let mut authority = table.authorize(handle, OWNER).unwrap();
            assert_eq!(authority.activate(2), Ok((ROOT, generation)));
        }
        assert_eq!(table.active_host_cpus(handle).unwrap(), 1 << 2);
        table.deactivate(handle, 2).unwrap();
        table.destroy(handle).unwrap();
        let replacement = table.create(OWNER, ROOT + PAGE_SIZE).unwrap();
        assert!(matches!(
            table.authorize(handle, OWNER),
            Err(AddressSpaceError::StaleHandle)
        ));
        assert_eq!(table.active_host_cpus(replacement).unwrap(), 0);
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
    fn validates_root_alignment_and_host_cpu_range() {
        let table = AddressSpaceTable::<1>::new();
        assert_eq!(
            table.create(OWNER, ROOT + 1),
            Err(AddressSpaceError::InvalidRootFrame)
        );
        let handle = table.create(OWNER, ROOT).unwrap();
        assert_eq!(
            table.activate(handle, MAX_HOST_CPUS),
            Err(AddressSpaceError::InvalidCpu)
        );
    }

    #[test]
    fn concurrent_activations_block_destroy_until_all_host_cpus_leave() {
        const CPU_COUNT: usize = 8;
        let table = Arc::new(AddressSpaceTable::<1>::new());
        let handle = table.create(OWNER, ROOT).unwrap();
        let all_active = Arc::new(Barrier::new(CPU_COUNT + 1));
        let may_leave = Arc::new(Barrier::new(CPU_COUNT + 1));

        let mut threads = std::vec::Vec::new();
        for host_cpu in 0..CPU_COUNT {
            let table = Arc::clone(&table);
            let all_active = Arc::clone(&all_active);
            let may_leave = Arc::clone(&may_leave);
            threads.push(thread::spawn(move || {
                table.activate(handle, host_cpu as u8).unwrap();
                all_active.wait();
                may_leave.wait();
                table.deactivate(handle, host_cpu as u8).unwrap();
            }));
        }

        all_active.wait();
        assert_eq!(table.destroy(handle), Err(AddressSpaceError::Busy));
        may_leave.wait();
        for thread in threads {
            thread.join().unwrap();
        }
        assert_eq!(table.destroy(handle), Ok(()));
    }

    #[test]
    fn page_table_change_targets_other_active_host_cpus() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        table.activate(handle, 1).unwrap();
        table.activate(handle, 3).unwrap();
        table.activate(handle, 5).unwrap();

        let first = table.page_table_changed(handle, 3).unwrap();
        assert_eq!(first.generation, 2);
        assert_eq!(first.active, (1 << 1) | (1 << 3) | (1 << 5));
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

    #[test]
    fn authorized_snapshot_preserves_identity_and_ack_protocol() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        table.activate(handle, 1).unwrap();
        table.activate(handle, 3).unwrap();
        let transaction = {
            let mut space = table.authorize(handle, OWNER).unwrap();
            assert_eq!(space.root(), ROOT);
            space.page_table_changed(1).unwrap()
        };
        assert_eq!(transaction.active, (1 << 1) | (1 << 3));
        assert_eq!(transaction.targets, 1 << 3);
        assert_eq!(transaction.generation, 2);
        assert_eq!(
            table.deactivate(handle, 3),
            Err(AddressSpaceError::ShootdownInProgress)
        );
        assert_eq!(
            table
                .authorize(handle, OWNER)
                .unwrap()
                .page_table_changed(1),
            Err(AddressSpaceError::ShootdownInProgress)
        );
        assert_eq!(
            table.acknowledge_tlb(handle, 3, transaction.generation),
            Ok(true)
        );
        table.deactivate(handle, 3).unwrap();
        let local = table
            .authorize(handle, OWNER)
            .unwrap()
            .page_table_changed(1)
            .unwrap();
        assert_eq!(local.active, 1 << 1);
        assert_eq!(local.targets, 0);
        assert_eq!(local.generation, 3);
    }

    #[test]
    fn unauthorized_or_stale_snapshot_cannot_mutate_slot() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        for owner in [0, OWNER + 1] {
            assert!(matches!(
                table.authorize(handle, owner),
                Err(AddressSpaceError::PermissionDenied)
            ));
        }
        assert_eq!(table.tlb_generation(handle), Ok(1));
        assert_eq!(table.shootdown_pending(handle), Ok(0));
        {
            let mut space = table.authorize(handle, OWNER).unwrap();
            assert_eq!(
                space.page_table_changed(MAX_HOST_CPUS),
                Err(AddressSpaceError::InvalidCpu)
            );
        }
        assert_eq!(table.tlb_generation(handle), Ok(1));
        table.destroy(handle).unwrap();
        let replacement = table.create(OWNER, ROOT + PAGE_SIZE).unwrap();
        assert!(matches!(
            table.authorize(handle, OWNER),
            Err(AddressSpaceError::StaleHandle)
        ));
        assert_eq!(
            table.authorize(replacement, OWNER).unwrap().root(),
            ROOT + PAGE_SIZE
        );
    }

    #[test]
    fn inactive_origin_snapshot_does_not_invent_a_local_target() {
        let table = AddressSpaceTable::<1>::new();
        let handle = table.create(OWNER, ROOT).unwrap();
        table.activate(handle, 3).unwrap();
        let transaction = table
            .authorize(handle, OWNER)
            .unwrap()
            .page_table_changed(1)
            .unwrap();
        assert_eq!(transaction.active, 1 << 3);
        assert_eq!(transaction.targets, 1 << 3);
        assert_eq!(
            table.acknowledge_tlb(handle, 3, transaction.generation),
            Ok(true)
        );
    }
}
