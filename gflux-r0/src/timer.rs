//! Flux iokd's deadline/pending-claim protocol, owned by the r0 sidecar.
use core::sync::atomic::{AtomicU64, Ordering};

const DELIVERY_PENDING: u64 = 1 << 63;

pub struct DeadlineTimer(AtomicU64);

impl DeadlineTimer {
    pub const fn new() -> Self {
        Self(AtomicU64::new(0))
    }

    pub fn arm(&self, now: u64, delta: u64) -> bool {
        let deadline = if delta == 0 {
            0
        } else {
            let Some(deadline) = now.checked_add(delta) else {
                return false;
            };
            if deadline >= DELIVERY_PENDING {
                return false;
            }
            deadline
        };
        self.0.store(deadline, Ordering::Release);
        true
    }

    pub fn poll(&self, now: u64, retry_delay: u64) -> bool {
        let old = self.0.load(Ordering::Acquire);
        if old == 0 || old & !DELIVERY_PENDING > now {
            return false;
        }
        let Some(retry) = now
            .checked_add(retry_delay)
            .filter(|time| *time < DELIVERY_PENDING)
        else {
            return false;
        };
        self.0
            .compare_exchange(
                old,
                retry | DELIVERY_PENDING,
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_ok()
    }

    pub fn claim(&self) -> bool {
        self.0
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |old| {
                (old & DELIVERY_PENDING != 0).then_some(0)
            })
            .is_ok()
    }
}

impl Default for DeadlineTimer {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn expires_and_claims_once() {
        let timer = DeadlineTimer::new();
        assert!(timer.arm(10, 10));
        assert!(!timer.poll(19, 5));
        assert!(timer.poll(20, 5));
        assert!(!timer.poll(24, 5));
        assert!(timer.claim());
        assert!(!timer.claim());
        assert!(!timer.poll(100, 5));
    }
    #[test]
    fn delayed_delivery_cannot_clear_rearmed_deadline() {
        let timer = DeadlineTimer::new();
        assert!(timer.arm(10, 10));
        assert!(timer.poll(20, 5));
        assert!(timer.arm(21, 50));
        assert!(!timer.claim());
        assert!(!timer.poll(70, 5));
        assert!(timer.poll(71, 5));
        assert!(timer.claim());
    }
    #[test]
    fn cancellation_and_overflow_preserve_protocol() {
        let timer = DeadlineTimer::new();
        assert!(timer.arm(1, 2));
        assert!(!timer.arm(DELIVERY_PENDING - 1, 2));
        assert!(timer.poll(3, 1));
        assert!(timer.arm(4, 0));
        assert!(!timer.claim());
    }
}
