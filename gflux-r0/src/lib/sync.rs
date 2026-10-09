//! Small x86 R0 synchronization building blocks, without a scheduler layer.
use core::cell::UnsafeCell;
use core::marker::PhantomData;
use core::mem::MaybeUninit;
use core::ops::{Deref, DerefMut};
use core::sync::atomic::{AtomicBool, AtomicU8, AtomicU64, Ordering};

#[repr(u8)]
enum Publication {
    Empty,
    Writing,
    Ready,
}

/// Publish an immutable result once. Only the publication word is atomic;
/// readers never observe a partial payload or race with a later rewrite.
pub struct OnceValue<T> {
    state: AtomicU8,
    value: UnsafeCell<MaybeUninit<T>>,
}

// SAFETY: one successful publisher owns initialization; Release/Acquire
// publishes the completed value, which is never mutated after Ready.
unsafe impl<T: Send + Sync> Sync for OnceValue<T> {}

impl<T> OnceValue<T> {
    pub const fn new() -> Self {
        Self {
            state: AtomicU8::new(Publication::Empty as u8),
            value: UnsafeCell::new(MaybeUninit::uninit()),
        }
    }

    pub fn publish(&self, value: T) -> Result<(), T> {
        if self
            .state
            .compare_exchange(
                Publication::Empty as u8,
                Publication::Writing as u8,
                Ordering::Acquire,
                Ordering::Relaxed,
            )
            .is_err()
        {
            return Err(value);
        }
        unsafe { (*self.value.get()).write(value) };
        self.state
            .store(Publication::Ready as u8, Ordering::Release);
        Ok(())
    }

    pub fn get(&self) -> Option<&T> {
        if self.state.load(Ordering::Acquire) != Publication::Ready as u8 {
            return None;
        }
        Some(unsafe { (*self.value.get()).assume_init_ref() })
    }
}

impl<T> Default for OnceValue<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T> Drop for OnceValue<T> {
    fn drop(&mut self) {
        if *self.state.get_mut() == Publication::Ready as u8 {
            unsafe { self.value.get_mut().assume_init_drop() };
        }
    }
}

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

/// Reserve CPU mailboxes instead of serializing unrelated publications.
/// A publisher must reserve every CPU whose request/ACK slot it may touch,
/// retain that reservation through ACK, and keep its descriptor alive.
/// Shared-map changes and CPU retirement reserve all bits. Publication to
/// disjoint CPU sets can proceed concurrently; overlapping sets cannot.
pub struct TargetLock {
    held: AtomicU64,
    exclusive: SpinLock<()>,
}

const TARGET_CPUS: u64 = (1 << crate::abi::GFLUX_MAX_R0CPUS) - 1;
const TARGET_EXCLUSIVE_PENDING: u64 = 1 << 63;

impl TargetLock {
    pub const fn new() -> Self {
        Self {
            held: AtomicU64::new(0),
            exclusive: SpinLock::new(()),
        }
    }

    pub fn try_lock_mask(&self, mask: u64) -> Option<TargetGuard<'_>> {
        assert!(mask != 0);
        let mask = if mask == u64::MAX { TARGET_CPUS } else { mask };
        assert_eq!(mask & !TARGET_CPUS, 0);
        let mut held = self.held.load(Ordering::Relaxed);
        loop {
            if held & (mask | TARGET_EXCLUSIVE_PENDING) != 0 {
                return None;
            }
            match self.held.compare_exchange_weak(
                held,
                held | mask,
                Ordering::Acquire,
                Ordering::Relaxed,
            ) {
                Ok(_) => {
                    return Some(TargetGuard {
                        lock: self,
                        mask,
                        pending: false,
                        _exclusive: None,
                    });
                }
                Err(actual) => held = actual,
            }
        }
    }

    pub fn lock_mask_with(&self, mask: u64, mut wait: impl FnMut()) -> TargetGuard<'_> {
        if mask == u64::MAX {
            return self.lock_with(wait);
        }
        loop {
            if let Some(guard) = self.try_lock_mask(mask) {
                return guard;
            }
            wait();
        }
    }

    /// Whole-machine transitions retain the original exclusive protocol.
    pub fn lock_with(&self, mut wait: impl FnMut()) -> TargetGuard<'_> {
        let exclusive = self.exclusive.lock_with(&mut wait);
        let mut guard = TargetGuard {
            lock: self,
            mask: 0,
            pending: true,
            _exclusive: Some(exclusive),
        };
        // Stop new private reservations while existing publishers drain.
        // Otherwise a stream of disjoint mms could starve a shared-map fence.
        self.held
            .fetch_or(TARGET_EXCLUSIVE_PENDING, Ordering::AcqRel);
        loop {
            if self
                .held
                .compare_exchange_weak(
                    TARGET_EXCLUSIVE_PENDING,
                    TARGET_EXCLUSIVE_PENDING | TARGET_CPUS,
                    Ordering::Acquire,
                    Ordering::Relaxed,
                )
                .is_ok()
            {
                guard.mask = TARGET_CPUS;
                return guard;
            }
            wait();
        }
    }
}

impl Default for TargetLock {
    fn default() -> Self {
        Self::new()
    }
}

pub struct TargetGuard<'a> {
    lock: &'a TargetLock,
    mask: u64,
    pending: bool,
    _exclusive: Option<SpinLockGuard<'a, ()>>,
}

impl Drop for TargetGuard<'_> {
    fn drop(&mut self) {
        let clear = self.mask
            | if self.pending {
                TARGET_EXCLUSIVE_PENDING
            } else {
                0
            };
        let previous = self.lock.held.fetch_and(!clear, Ordering::Release);
        assert_eq!(previous & self.mask, self.mask);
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
        SpinLockGuard {
            lock: self,
            _data: PhantomData,
        }
    }

    #[inline]
    pub fn try_lock(&self) -> Option<SpinLockGuard<'_, T>> {
        self.locked
            .compare_exchange(false, true, Ordering::Acquire, Ordering::Relaxed)
            .ok()
            .map(|_| SpinLockGuard {
                lock: self,
                _data: PhantomData,
            })
    }
}

#[must_use = "dropping the guard releases the lock"]
/// Sharing a guard also shares its `&T`, so it requires `T: Sync`.
///
/// ```compile_fail
/// use core::cell::Cell;
/// use gflux_r0::sync::SpinLock;
/// let lock = SpinLock::new(Cell::new(0));
/// let guard = lock.lock();
/// std::thread::scope(|scope| { scope.spawn(|| guard.set(1)); });
/// ```
pub struct SpinLockGuard<'a, T> {
    lock: &'a SpinLock<T>,
    _data: PhantomData<&'a mut T>,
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
    fn target_reservations_overlap_only_when_their_cpu_sets_overlap() {
        let lock = TargetLock::new();
        let first = lock.try_lock_mask(0b0011).unwrap();
        assert!(lock.try_lock_mask(0b0010).is_none());
        let other = lock.try_lock_mask(0b1100).unwrap();
        assert!(lock.try_lock_mask(u64::MAX).is_none());
        drop(first);
        let reused = lock.try_lock_mask(0b0011).unwrap();
        assert!(lock.try_lock_mask(0b0100).is_none());
        drop(reused);
        drop(other);
        let all = lock.try_lock_mask(u64::MAX).unwrap();
        assert!(lock.try_lock_mask(1 << 15).is_none());
        drop(all);
        assert!(lock.try_lock_mask(1 << 15).is_some());
    }

    #[test]
    fn overlapping_target_publishers_never_enter_together() {
        let lock = Arc::new(TargetLock::new());
        let active = Arc::new(AtomicU64::new(0));
        let mut threads = std::vec::Vec::new();
        for mask in [0b0011, 0b0110, 0b1100, 0b1001] {
            let lock = Arc::clone(&lock);
            let active = Arc::clone(&active);
            threads.push(thread::spawn(move || {
                for _ in 0..2000 {
                    let _guard = lock.lock_mask_with(mask, core::hint::spin_loop);
                    assert_eq!(active.fetch_or(mask, Ordering::SeqCst) & mask, 0);
                    thread::yield_now();
                    assert_eq!(active.fetch_and(!mask, Ordering::SeqCst) & mask, mask);
                }
            }));
        }
        for thread in threads {
            thread.join().unwrap();
        }
        assert_eq!(active.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn disjoint_target_publisher_can_complete_while_another_is_held() {
        let lock = Arc::new(TargetLock::new());
        let held = lock.try_lock_mask(0b0011).unwrap();
        let other = Arc::clone(&lock);
        let (send, receive) = std::sync::mpsc::channel();
        let thread = thread::spawn(move || {
            let _guard = other.lock_mask_with(0b1100, core::hint::spin_loop);
            send.send(()).unwrap();
        });
        receive
            .recv_timeout(std::time::Duration::from_secs(2))
            .unwrap();
        drop(held);
        thread.join().unwrap();
    }

    #[test]
    fn shared_fence_stops_new_private_reservations_until_completion() {
        let lock = Arc::new(TargetLock::new());
        let first = lock.try_lock_mask(1).unwrap();
        let other = Arc::clone(&lock);
        let (entered, receive) = std::sync::mpsc::channel();
        let (release, done) = std::sync::mpsc::channel();
        let thread = thread::spawn(move || {
            let _guard = other.lock_with(core::hint::spin_loop);
            entered.send(()).unwrap();
            done.recv().unwrap();
        });
        while lock.held.load(Ordering::Acquire) & TARGET_EXCLUSIVE_PENDING == 0 {
            thread::yield_now();
        }
        assert!(lock.try_lock_mask(2).is_none());
        drop(first);
        receive
            .recv_timeout(std::time::Duration::from_secs(2))
            .unwrap();
        assert!(lock.try_lock_mask(2).is_none());
        release.send(()).unwrap();
        thread.join().unwrap();
        assert!(lock.try_lock_mask(2).is_some());
    }

    #[test]
    fn guard_serializes_plain_data_and_releases_on_drop() {
        let value = Arc::new(SpinLock::new(0_u64));
        let mut threads = std::vec::Vec::new();
        for _ in 0..4 {
            let value = Arc::clone(&value);
            threads.push(thread::spawn(move || {
                for _ in 0..1000 {
                    *value.lock() += 1;
                }
            }));
        }
        for thread in threads {
            thread.join().unwrap();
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

    #[test]
    fn published_payload_is_complete_and_never_replaced() {
        let value = Arc::new(OnceValue::new());
        assert!(value.get().is_none());
        let writers: std::vec::Vec<_> = (0_u64..8)
            .map(|index| {
                let value = value.clone();
                thread::spawn(move || value.publish((index, !index)).is_ok())
            })
            .collect();
        // Reading before all publishers finish is also safe: it is either None
        // or the entire immutable pair. Wait separately using the ready word.
        while value.get().is_none() {
            thread::yield_now();
        }
        let first = *value.get().unwrap();
        assert_eq!(first.1, !first.0);
        let winners = writers
            .into_iter()
            .map(|writer| usize::from(writer.join().unwrap()))
            .sum::<usize>();
        assert_eq!(winners, 1);
        assert_eq!(value.publish((99, 0)), Err((99, 0)));
        assert_eq!(value.get(), Some(&first));
    }
}
