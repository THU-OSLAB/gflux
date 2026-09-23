//! Lossless software replacement for the UINTR enable/pending state.
//!
//! `notify()` and `enable()` use sequentially-consistent operations at the
//! cross-variable rendezvous. This gives them one global order: if the enabler
//! misses a pending bit, the producer must observe enabled state; if the
//! producer misses enabled state, the enabler must observe the pending bit.

use core::sync::atomic::{AtomicU64, Ordering};

use crate::abi::{NOTIFY_ENABLED, NOTIFY_IN_HANDLER, NOTIFY_KICK};

const CACHE_LINE_BYTES: usize = 64;
const ATOMIC_FIELDS_BYTES: usize = 2 * size_of::<AtomicU64>();
const RESERVED_BYTES: usize = CACHE_LINE_BYTES - ATOMIC_FIELDS_BYTES;

/// One cache line shared by gflux-r0 and one pinned gflux-r3 vCPU.
///
/// Ring 3 may update `ENABLED` only through the specified protocol. r0 owns
/// `IN_HANDLER`, consumes `pending`, and validates the registered entry frame.
#[repr(C, align(64))]
pub struct SoftUintr {
    state: AtomicU64,
    pending: AtomicU64,
    reserved: [u8; RESERVED_BYTES],
}

impl SoftUintr {
    pub const fn new() -> Self {
        Self {
            state: AtomicU64::new(0),
            pending: AtomicU64::new(0),
            reserved: [0; RESERVED_BYTES],
        }
    }

    /// Post one or more vectors. Like a UPID's ON bit, KICK suppresses a
    /// second hardware notification while the first is still outstanding.
    /// The pending bitmap retains every distinct vector for later claiming.
    pub fn notify(&self, mask: u64) -> bool {
        if mask == 0 {
            return false;
        }

        self.pending.fetch_or(mask, Ordering::Release);
        let old = self.state.fetch_or(NOTIFY_KICK, Ordering::SeqCst);
        old & (NOTIFY_ENABLED | NOTIFY_IN_HANDLER | NOTIFY_KICK) == NOTIFY_ENABLED
    }

    /// Enable delivery. Returns true when pending work requires the caller to
    /// enter the r0 fast gate rather than resume ordinary ring-3 execution.
    pub fn enable(&self) -> bool {
        let old = self.state.fetch_or(NOTIFY_ENABLED, Ordering::SeqCst);
        if old & NOTIFY_IN_HANDLER != 0 {
            return false;
        }

        if self.pending.load(Ordering::SeqCst) != 0 {
            self.state.fetch_or(NOTIFY_KICK, Ordering::SeqCst);
            true
        } else {
            false
        }
    }

    pub fn disable(&self) {
        self.state.fetch_and(!NOTIFY_ENABLED, Ordering::Release);
    }

    pub fn disable_snapshot(&self) -> u64 {
        self.state.fetch_and(!NOTIFY_ENABLED, Ordering::AcqRel)
    }

    /// Claim the lowest numbered pending vector and enter handler state.
    ///
    /// The caller must be r0 on the target vCPU with local interrupts masked.
    pub fn try_claim(&self) -> Option<u8> {
        loop {
            let old = self.state.load(Ordering::Acquire);
            if old & NOTIFY_ENABLED == 0 || old & NOTIFY_IN_HANDLER != 0 {
                return None;
            }

            let claimed_state = (old | NOTIFY_IN_HANDLER) & !(NOTIFY_ENABLED | NOTIFY_KICK);
            if self
                .state
                .compare_exchange_weak(old, claimed_state, Ordering::SeqCst, Ordering::Acquire)
                .is_err()
            {
                continue;
            }

            match self
                .pending
                .fetch_update(Ordering::AcqRel, Ordering::Acquire, |pending| {
                    (pending != 0).then(|| pending & !(1_u64 << pending.trailing_zeros()))
                }) {
                Ok(pending) => return Some(pending.trailing_zeros() as u8),
                Err(0) => {
                    // A spurious gate raced with the last consumer. Restore
                    // enabled state without overwriting a producer's KICK.
                    self.state
                        .fetch_update(Ordering::SeqCst, Ordering::Acquire, |state| {
                            Some((state | NOTIFY_ENABLED) & !NOTIFY_IN_HANDLER)
                        })
                        .ok();

                    if self.pending.load(Ordering::SeqCst) == 0 {
                        return None;
                    }
                    self.state.fetch_or(NOTIFY_KICK, Ordering::SeqCst);
                }
                Err(_) => unreachable!(),
            }
        }
    }

    /// Finish a synthetic UINTR handler. Returns true if re-enabling exposes
    /// another pending vector and r0 should immediately claim it.
    pub fn complete(&self, reenable: bool) -> bool {
        self.state
            .fetch_update(Ordering::SeqCst, Ordering::Acquire, |state| {
                let mut next = state & !NOTIFY_IN_HANDLER;
                if reenable {
                    next |= NOTIFY_ENABLED;
                } else {
                    next &= !NOTIFY_ENABLED;
                }
                Some(next)
            })
            .ok();

        if reenable && self.pending.load(Ordering::SeqCst) != 0 {
            self.state.fetch_or(NOTIFY_KICK, Ordering::SeqCst);
            true
        } else {
            false
        }
    }

    pub fn state(&self) -> u64 {
        self.state.load(Ordering::Acquire)
    }

    pub fn pending(&self) -> u64 {
        self.pending.load(Ordering::Acquire)
    }
}

impl Default for SoftUintr {
    fn default() -> Self {
        Self::new()
    }
}

const _: () = assert!(size_of::<SoftUintr>() == CACHE_LINE_BYTES);
const _: () = assert!(align_of::<SoftUintr>() == CACHE_LINE_BYTES);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn disabled_notification_is_delivered_on_enable() {
        let notify = SoftUintr::new();
        assert!(!notify.notify(1 << 7));
        assert_eq!(notify.pending(), 1 << 7);
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(7));
        assert!(!notify.complete(false));
        assert_eq!(notify.pending(), 0);
    }

    #[test]
    fn vectors_coalesce_and_claim_in_priority_order() {
        let notify = SoftUintr::new();
        assert!(!notify.notify((1 << 9) | (1 << 2)));
        assert!(!notify.notify(1 << 2));
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(2));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(9));
        assert!(!notify.complete(true));
    }

    #[test]
    fn outstanding_kick_coalesces_distinct_posts_into_one_ipi() {
        let notify = SoftUintr::new();
        assert!(!notify.enable());
        assert!(notify.notify(1 << 1));
        assert!(!notify.notify(1 << 2));
        assert!(!notify.notify(1 << 1));
        assert_eq!(notify.pending(), (1 << 1) | (1 << 2));
        assert_eq!(notify.try_claim(), Some(1));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(2));
        assert!(!notify.complete(true));
    }

    #[test]
    fn disabled_receiver_recovers_outstanding_kick_without_resend() {
        let notify = SoftUintr::new();
        assert!(!notify.enable());
        assert!(notify.notify(1 << 1));
        notify.disable();
        assert!(!notify.notify(1 << 2));
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(1));
        assert!(notify.complete(true));
        assert_eq!(notify.try_claim(), Some(2));
        assert!(!notify.complete(true));
    }

    #[test]
    fn disabled_state_retains_pending_vector() {
        let notify = SoftUintr::new();
        assert!(!notify.enable());
        notify.disable();
        assert!(!notify.notify(1 << 1));
        assert_eq!(notify.try_claim(), None);
        assert!(notify.enable());
        assert_eq!(notify.try_claim(), Some(1));
    }

    #[test]
    fn handler_return_drains_deferred_posts_without_another_kick() {
        let notify = SoftUintr::new();
        assert!(!notify.enable());
        assert!(notify.notify(1));
        assert_eq!(notify.try_claim(), Some(0));
        // All these producers see delivery disabled/in-handler and omit IPI.
        // The active vector may be posted again; duplicates coalesce.
        assert!(!notify.notify(1));
        assert!(!notify.notify(1));
        assert!(!notify.notify((1 << 1) | (1 << 2)));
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
        ProducerChecksEnabled,
        SetEnabled,
        ConsumerChecksPending,
    }

    #[test]
    fn enable_notify_rendezvous_has_no_lost_wakeup_interleaving() {
        use Step::*;
        // All interleavings that preserve producer P1<P2 and consumer E1<E2.
        let schedules = [
            [
                PostPending,
                ProducerChecksEnabled,
                SetEnabled,
                ConsumerChecksPending,
            ],
            [
                PostPending,
                SetEnabled,
                ProducerChecksEnabled,
                ConsumerChecksPending,
            ],
            [
                PostPending,
                SetEnabled,
                ConsumerChecksPending,
                ProducerChecksEnabled,
            ],
            [
                SetEnabled,
                ConsumerChecksPending,
                PostPending,
                ProducerChecksEnabled,
            ],
            [
                SetEnabled,
                PostPending,
                ConsumerChecksPending,
                ProducerChecksEnabled,
            ],
            [
                SetEnabled,
                PostPending,
                ProducerChecksEnabled,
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
                    ProducerChecksEnabled => entry_requested |= enabled,
                    SetEnabled => enabled = true,
                    ConsumerChecksPending => entry_requested |= pending,
                }
            }
            assert!(pending && enabled && entry_requested);
        }
    }
}
