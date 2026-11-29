//! Reliable-IPI notification protocol. Every post is followed by a hardware
//! IPI, ordered after the pending write by the LAPIC sender. A clock batch
//! can cover multiple resident endpoints on one VM CPU with one IPI. Only the receiving
//! CPU updates state; masked arrivals retain pending until its local enable
//! check. No producer reads ENABLED, and no cross-CPU KICK handshake is needed.

use core::sync::atomic::{AtomicU64, Ordering};

use gflux_abi::uos::abi::{NOTIFY_ENABLED, NOTIFY_IN_HANDLER};

const CACHE_LINE_BYTES: usize = 64;
const ATOMIC_FIELDS_BYTES: usize = 2 * size_of::<AtomicU64>();
const RESERVED_BYTES: usize = CACHE_LINE_BYTES - ATOMIC_FIELDS_BYTES;

/// One cache line shared by host/uos and one pinned linux host_cpu.
///
/// Ring 3 may update `ENABLED` only through the specified protocol. host owns
/// `IN_HANDLER`, consumes `pending`, and validates the registered entry frame.
#[repr(C, align(64))]
pub struct NotifyState {
    state: AtomicU64,
    pending: AtomicU64,
    reserved: [u8; RESERVED_BYTES],
}

impl NotifyState {
    pub const fn new() -> Self {
        Self {
            state: AtomicU64::new(0),
            pending: AtomicU64::new(0),
            reserved: [0; RESERVED_BYTES],
        }
    }

    /// Publish vectors before an unconditional, ordered hardware IPI. Repeated
    /// posts of the same bit coalesce, just as APIC IRR bits do.
    pub fn notify(&self, mask: u64) -> bool {
        if mask == 0 {
            return false;
        }
        self.pending.fetch_or(mask, Ordering::Release);
        true
    }

    /// Enable delivery. Returns true when pending work requires the caller to
    /// enter the host fast gate rather than resume ordinary ring-3 execution.
    pub fn enable(&self) -> bool {
        let old = self.state.load(Ordering::Relaxed);
        self.state.store(old | NOTIFY_ENABLED, Ordering::Release);
        old & NOTIFY_IN_HANDLER == 0 && self.pending.load(Ordering::Acquire) != 0
    }

    pub fn disable(&self) {
        self.state.store(
            self.state.load(Ordering::Relaxed) & !NOTIFY_ENABLED,
            Ordering::Release,
        );
    }

    pub fn disable_snapshot(&self) -> u64 {
        let old = self.state.load(Ordering::Relaxed);
        self.state.store(old & !NOTIFY_ENABLED, Ordering::Release);
        old
    }

    /// Claim the lowest numbered pending vector and enter handler state.
    ///
    /// The caller must be host on the target host_cpu with local interrupts masked.
    pub fn try_claim(&self) -> Option<u8> {
        let old = self.state.load(Ordering::Relaxed);
        if old & NOTIFY_ENABLED == 0 || old & NOTIFY_IN_HANDLER != 0 {
            return None;
        }
        self.state.store(
            (old | NOTIFY_IN_HANDLER) & !NOTIFY_ENABLED,
            Ordering::Release,
        );
        match self
            .pending
            .try_update(Ordering::AcqRel, Ordering::Acquire, |pending| {
                (pending != 0).then(|| pending & !(1_u64 << pending.trailing_zeros()))
            }) {
            Ok(pending) => Some(pending.trailing_zeros() as u8),
            Err(_) => {
                self.state.store(old, Ordering::Release);
                // A concurrent later post carries its own hardware IPI.
                None
            }
        }
    }

    /// Finish one IRQ handler. Returns true if re-enabling exposes
    /// another pending vector and host should immediately claim it.
    pub fn complete(&self, reenable: bool) -> bool {
        self.state
            .store(if reenable { NOTIFY_ENABLED } else { 0 }, Ordering::Release);
        reenable && self.pending.load(Ordering::Acquire) != 0
    }

    pub fn state(&self) -> u64 {
        self.state.load(Ordering::Acquire)
    }

    pub fn pending(&self) -> u64 {
        self.pending.load(Ordering::Acquire)
    }
}

impl Default for NotifyState {
    fn default() -> Self {
        Self::new()
    }
}

const _: () = assert!(size_of::<NotifyState>() == CACHE_LINE_BYTES);
const _: () = assert!(align_of::<NotifyState>() == CACHE_LINE_BYTES);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn disabled_notification_is_delivered_on_enable() {
        let notify = NotifyState::new();
        assert!(notify.notify(1 << 7));
        assert_eq!(notify.pending(), 1 << 7);
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(7));
        assert!(!notify.complete(false));
        assert_eq!(notify.pending(), 0);
    }

    #[test]
    fn vectors_coalesce_and_claim_in_priority_order() {
        let notify = NotifyState::new();
        assert!(notify.notify((1 << 9) | (1 << 2)));
        assert!(notify.notify(1 << 2));
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(2));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(9));
        assert!(!notify.complete(true));
    }

    #[test]
    fn every_post_requests_ipi_while_pending_bits_coalesce() {
        let notify = NotifyState::new();
        assert!(!notify.enable());
        assert!(notify.notify(1 << 1));
        assert!(notify.notify(1 << 2));
        assert!(notify.notify(1 << 1));
        assert_eq!(notify.pending(), (1 << 1) | (1 << 2));
        assert_eq!(notify.try_claim(), Some(1));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(2));
        assert!(!notify.complete(true));
    }

    #[test]
    fn disabled_receiver_drains_pending_on_enable() {
        let notify = NotifyState::new();
        assert!(!notify.enable());
        assert!(notify.notify(1 << 1));
        notify.disable();
        assert!(notify.notify(1 << 2));
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(1));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(2));
        assert!(!notify.complete(true));
    }

    #[test]
    fn disabled_state_retains_pending_vector() {
        let notify = NotifyState::new();
        assert!(!notify.enable());
        notify.disable();
        assert!(notify.notify(1 << 1));
        assert_eq!(notify.try_claim(), None);
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(1));
    }

    #[test]
    fn handler_return_drains_masked_arrivals() {
        let notify = NotifyState::new();
        assert!(!notify.enable());
        assert!(notify.notify(1));
        assert_eq!(notify.try_claim(), Some(0));
        // Hardware arrivals during the handler cannot admit another handler.
        // The active vector may be posted again; duplicates coalesce.
        assert!(notify.notify(1));
        assert!(notify.notify(1));
        assert!(notify.notify((1 << 1) | (1 << 2)));
        for vector in 0..3 {
            assert!(notify.complete(true));
            assert_eq!(notify.try_claim(), Some(vector));
        }
        assert!(!notify.complete(true));
        assert_eq!(notify.pending(), 0);
        assert_eq!(notify.state(), NOTIFY_ENABLED);
    }

    #[derive(Clone, Copy)]
    enum Step {
        PostPending,
        HardwareIpiArrives,
        SetEnabled,
        ConsumerChecksPending,
    }

    #[test]
    fn reliable_ipi_and_local_enable_cover_every_arrival_order() {
        use Step::*;
        // Ordered pending publication P < hardware arrival I; local enable E < check C.
        // If I precedes E, C observes P. If I follows E, I admits delivery.
        // Pending is retained when I arrives masked, not retried by the sender.
        let schedules = [
            [
                PostPending,
                HardwareIpiArrives,
                SetEnabled,
                ConsumerChecksPending,
            ],
            [
                PostPending,
                SetEnabled,
                HardwareIpiArrives,
                ConsumerChecksPending,
            ],
            [
                PostPending,
                SetEnabled,
                ConsumerChecksPending,
                HardwareIpiArrives,
            ],
            [
                SetEnabled,
                ConsumerChecksPending,
                PostPending,
                HardwareIpiArrives,
            ],
            [
                SetEnabled,
                PostPending,
                ConsumerChecksPending,
                HardwareIpiArrives,
            ],
            [
                SetEnabled,
                PostPending,
                HardwareIpiArrives,
                ConsumerChecksPending,
            ],
        ];

        for schedule in schedules {
            let mut pending = false;
            let mut enabled = false;
            let mut entry_requested = false;
            for step in schedule {
                match step {
                    PostPending => pending = true,
                    HardwareIpiArrives => entry_requested |= enabled,
                    SetEnabled => enabled = true,
                    ConsumerChecksPending => entry_requested |= pending,
                }
            }
            assert!(pending && enabled && entry_requested);
        }
    }
}
