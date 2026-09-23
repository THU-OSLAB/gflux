//! Small x86 R0 synchronization building blocks, without a scheduler layer.
use core::cell::UnsafeCell;
use core::ops::{Deref, DerefMut};
use core::sync::atomic::{AtomicBool, Ordering};

/// One cache-line stride for independently written cross-CPU objects.
#[repr(C, align(64))]
pub struct CacheAligned<T>(T);

impl<T> CacheAligned<T> {
    pub const fn new(value: T) -> Self {
        Self(value)
    }
}

impl<T> Deref for CacheAligned<T> {
    type Target = T;

    fn deref(&self) -> &T {
        &self.0
    }
}

impl<T> DerefMut for CacheAligned<T> {
    fn deref_mut(&mut self) -> &mut T {
        &mut self.0
    }
}

/// Guarded data uses ordinary fields; only the lock word is atomic. Like a
/// raw kernel spinlock, callers must already exclude an interrupt handler
/// that could take the same lock on this CPU.
pub struct SpinLock<T> {
    locked: AtomicBool,
    data: UnsafeCell<T>,
}

// SAFETY: a guard is the only way to access `data`, and the Acquire/Release
// lock permits exactly one guard. T need only be movable between CPUs.
unsafe impl<T: Send> Sync for SpinLock<T> {}

impl<T> SpinLock<T> {
    pub const fn new(data: T) -> Self {
        Self {
            locked: AtomicBool::new(false),
            data: UnsafeCell::new(data),
        }
    }

    #[inline]
    pub fn lock(&self) -> SpinLockGuard<'_, T> {
        self.lock_with(core::hint::spin_loop)
    }

    /// `wait` runs only while contended. MM callers can retire incoming TLB
    /// requests here instead of spinning with a blocked shootdown pending.
    #[inline]
    pub fn lock_with(&self, mut wait: impl FnMut()) -> SpinLockGuard<'_, T> {
        while self
            .locked
            .compare_exchange_weak(false, true, Ordering::Acquire, Ordering::Relaxed)
            .is_err()
        {
            while self.locked.load(Ordering::Relaxed) {
                wait();
            }
        }
        SpinLockGuard { lock: self }
    }

    #[inline]
    pub fn try_lock(&self) -> Option<SpinLockGuard<'_, T>> {
        self.locked
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .ok()
            .map(|_| SpinLockGuard { lock: self })
    }
}

#[must_use = "dropping the guard releases the lock"]
pub struct SpinLockGuard<'a, T> {
    lock: &'a SpinLock<T>,
}

impl<T> Deref for SpinLockGuard<'_, T> {
    type Target = T;

    fn deref(&self) -> &T {
        // SAFETY: this guard holds the exclusive lock.
        unsafe { &*self.lock.data.get() }
    }
}

impl<T> DerefMut for SpinLockGuard<'_, T> {
    fn deref_mut(&mut self) -> &mut T {
        // SAFETY: this guard holds the exclusive lock.
        unsafe { &mut *self.lock.data.get() }
    }
}

impl<T> Drop for SpinLockGuard<'_, T> {
    fn drop(&mut self) {
        self.lock.locked.store(false, Ordering::Release);
    }
}

#[cfg(test)]
mod tests {
    extern crate std;

    use super::*;
    use core::sync::atomic::AtomicU64;
    use std::sync::Arc;
    use std::thread;

    #[test]
    fn guard_serializes_plain_data_and_releases_on_drop() {
        let value = Arc::new(SpinLock::new(0_u64));
        let mut workers = std::vec::Vec::new();
        for _ in 0..4 {
            let value = Arc::clone(&value);
            workers.push(thread::spawn(move || {
                for _ in 0..1000 {
                    *value.lock() += 1;
                }
            }));
        }
        for worker in workers {
            worker.join().unwrap();
        }
        assert_eq!(*value.lock(), 4000);
        let guard = value.try_lock().unwrap();
        assert!(value.try_lock().is_none());
        drop(guard);
        assert!(value.try_lock().is_some());
    }

    #[test]
    fn cache_aligned_elements_never_share_a_line() {
        let values = [CacheAligned::new(0_u64), CacheAligned::new(1_u64)];
        assert_eq!(size_of::<CacheAligned<u64>>(), 64);
        assert_eq!(align_of::<CacheAligned<u64>>(), 64);
        assert_eq!(
            (&values[1] as *const _ as usize) - (&values[0] as *const _ as usize),
            64
        );
    }

    #[test]
    fn contended_wait_hook_runs_until_guard_is_released() {
        let lock = Arc::new(SpinLock::new(()));
        let entered = Arc::new(AtomicU64::new(0));
        let held = lock.lock();
        let other_lock = Arc::clone(&lock);
        let other_entered = Arc::clone(&entered);
        let waiter = thread::spawn(move || {
            let _guard = other_lock.lock_with(|| {
                other_entered.fetch_add(1, Ordering::Relaxed);
                core::hint::spin_loop();
            });
        });
        while entered.load(Ordering::Relaxed) == 0 {
            thread::yield_now();
        }
        drop(held);
        waiter.join().unwrap();
    }
}
