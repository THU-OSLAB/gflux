//! Publish an immutable payload exactly once.
use core::cell::UnsafeCell;
use core::mem::MaybeUninit;
use core::sync::atomic::{AtomicU8, Ordering};

#[repr(u8)]
enum Publication {
    Empty,
    Writing,
    Ready,
}

/// Publish an immutable result once. Only the publication word is atomic;
/// readers never observe a partial payload or race with a later update.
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

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;
    use std::thread;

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
