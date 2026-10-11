//! TLB publication, target reservation and completion, owned by MM.
use crate::sync::CacheAligned;
use crate::{
    MAX_CPUS,
    cpu::{
        lapic::LocalApic,
        smp::{count_owner_path, local_state, online_mask},
    },
};
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};
pub(crate) const VECTOR: u8 = 0xef;
/// Coordinator-written request and CPU-written acknowledgement are distinct
/// cache lines. Neither shares a line with notification or timer state.
pub(crate) struct TlbRequest {
    pub(crate) generation: AtomicU64,
    scope: AtomicPtr<super::tlb::Invalidation>,
}

pub(crate) struct TlbMailbox {
    pub(crate) request: CacheAligned<TlbRequest>,
    pub(crate) ack: CacheAligned<AtomicU64>,
}

impl TlbMailbox {
    pub(crate) const fn new() -> Self {
        Self {
            request: CacheAligned::new(TlbRequest {
                generation: AtomicU64::new(0),
                scope: AtomicPtr::new(core::ptr::null_mut()),
            }),
            ack: CacheAligned::new(AtomicU64::new(0)),
        }
    }
}
const _: () = assert!(size_of::<TlbMailbox>() == 128);

pub(crate) fn tlb_mailbox(cpu: usize) -> &'static TlbMailbox {
    crate::sched::tlb_mailbox(cpu)
}

/// r0 control traffic is independent of r3's software IRQ-enable state.
/// Snapshot the request before invalidation; never acknowledge a newer
/// generation read only after the flush has already completed.
pub fn handle_tlb_interrupt() {
    poll_tlb_request();
    LocalApic::current().eoi();
}

/// A CPU spinning inside a CLI syscall must still retire private r0 TLB work.
/// No r3 handler or shared state is touched, and the later hardware IPI owns EOI.
pub fn poll_tlb_request() {
    let local = tlb_mailbox(local_state().id());
    let generation = local.request.generation.load(Ordering::Acquire);
    if local.ack.load(Ordering::Acquire) == generation {
        return;
    }
    // No nested consumer may ACK while this CPU is copying the descriptor.
    // Recheck after disabling IRQs, since an intervening IPI may finish it.
    let _irq = crate::cpu::irq::IrqSave::new();
    let generation = local.request.generation.load(Ordering::Acquire);
    if local.ack.load(Ordering::Acquire) == generation {
        return;
    }
    let pointer = local.request.scope.load(Ordering::Relaxed);
    // SAFETY: the coordinator publishes an immutable Copy descriptor before
    // the generation's Release store and retains it until every ACK Acquire.
    // Copy it before ACK; completed/late IPIs never dereference stale pointers.
    // Null is the boot-only full-flush request, with no borrowed descriptor.
    let scope = if pointer.is_null() {
        crate::mm::tlb::Invalidation::All { owner: 0 }
    } else {
        unsafe { pointer.read() }
    };
    count_owner_path(scope.owner(), crate::abi::PathCounter::TlbIpis);
    scope.apply();
    local.ack.fetch_max(generation, Ordering::Release);
}

pub(crate) fn request_tlb_flush(lapic: &LocalApic, target: u8, generation: u64) {
    let request = &tlb_mailbox(usize::from(target)).request;
    request
        .scope
        .store(core::ptr::null_mut(), Ordering::Relaxed);
    request.generation.store(generation, Ordering::Release);
    lapic.send_ipi(target, VECTOR);
}

/// The loader reuses physical probe frames for Linux. Revoke the probe's
/// user aliases and wait for every CPU's TLB before writing those frames.
pub fn synchronize_loader_mappings() {
    synchronize_mappings(online_mask());
}

pub(crate) static COORDINATOR: CacheAligned<crate::sync::TargetLock> =
    CacheAligned::new(crate::sync::TargetLock::new());

/// A permanently halted r0cpu cannot acknowledge future IPIs. Finish any
/// earlier request and remove it from target snapshots under the same lock
/// used by publishers. Its core assignment and Linux memory remain reserved.
pub fn synchronize_mappings(mask: u64) {
    synchronize_tlb(
        mask,
        crate::mm::tlb::Invalidation::All {
            owner: crate::instance::current_owner(),
        },
    );
}

pub fn synchronize_tlb(mask: u64, scope: crate::mm::tlb::Invalidation) {
    if mask == 0 {
        return;
    }
    let current = local_state().id();
    // The caller holds the address-space lifetime lock and excludes local
    // IRQs. An exact self-only private snapshot publishes no remote request;
    // the executing CPU cannot retire underneath it. It therefore needs no
    // global publisher lock. Never prune remote bits before this decision:
    // retirement and shared-kernel fences retain the coordinated path below.
    if mask == 1_u64 << current && matches!(scope, crate::mm::tlb::Invalidation::Private { .. }) {
        scope.apply();
        return;
    }
    // Reserve the complete caller snapshot, before pruning offline bits.
    // CPU retirement reserves all bits and can only shrink this snapshot.
    // Reserving through ACK keeps each per-CPU mailbox single-publisher and
    // each stack-owned descriptor live. Disjoint private mms can overlap;
    // shared mappings still exclude every publisher, including inactive tags.
    let reservation = if matches!(scope, crate::mm::tlb::Invalidation::All { .. }) {
        u64::MAX
    } else {
        mask
    };
    let _coordinator = COORDINATOR.lock_mask_with(reservation, poll_tlb_request);
    // A r0cpu may have retired while this sender waited for its mailboxes.
    let online = online_mask() & mask;
    if online & !(1_u64 << current) == 0 {
        if online & (1_u64 << current) != 0 {
            scope.apply();
        }
        return;
    }
    let mut requested = [0_u64; MAX_CPUS];
    let lapic = LocalApic::current();
    for (id, requested_generation) in requested.iter_mut().enumerate() {
        if id == current || online & (1_u64 << id) == 0 {
            continue;
        }
        let remote = tlb_mailbox(id);
        let generation = remote
            .request
            .generation
            .load(Ordering::Acquire)
            .checked_add(1)
            .expect("TLB generation exhausted");
        remote
            .request
            .scope
            .store(core::ptr::from_ref(&scope).cast_mut(), Ordering::Relaxed);
        remote
            .request
            .generation
            .store(generation, Ordering::Release);
        *requested_generation = generation;
    }
    // Publish every generation before sending any IPI. A receiver may also
    // assist by polling; acknowledgements still follow actual invalidation.
    lapic.send_ipi_mask(online & !(1_u64 << current), VECTOR);
    // Overlap the sender's invalidation with remote delivery. Only R0-owned
    // storage is touched before this point; no affected R3 mapping is used.
    // Local completion still precedes the return and every reclaim decision.
    if online & (1_u64 << current) != 0 {
        scope.apply();
    }
    for (id, generation) in requested.into_iter().enumerate() {
        if generation == 0 {
            continue;
        }
        while tlb_mailbox(id).ack.load(Ordering::Acquire) != generation {
            poll_tlb_request();
            core::hint::spin_loop();
        }
    }
}
