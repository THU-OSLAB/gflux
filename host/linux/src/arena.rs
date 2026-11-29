//! Shared runtime heap. Addresses remain stable across synthetic host mm views.
//! Allocation is lock-free and monotonic for one isolated host process.
use crate::memory::{Mapping, PageSize};
use std::alloc::{GlobalAlloc, Layout, System};
use std::io;
use std::ptr;
use std::sync::atomic::{AtomicUsize, Ordering};

pub const BYTES: usize = 512 << 20;
static ARENA: Arena = Arena::new();

pub struct Arena {
    base: AtomicUsize,
    end: AtomicUsize,
    next: AtomicUsize,
}

impl Default for Arena {
    fn default() -> Self {
        Self::new()
    }
}

impl Arena {
    pub const fn new() -> Self {
        Self {
            base: AtomicUsize::new(0),
            end: AtomicUsize::new(0),
            next: AtomicUsize::new(0),
        }
    }

    /// Install once, before any CPU can enter another host mm. The arena is
    /// retained until process exit; freeing an object never reuses its address.
    pub fn install(&self, mapping: Mapping) -> io::Result<()> {
        let base = mapping.address();
        let end = base
            .checked_add(mapping.len())
            .ok_or_else(|| io::Error::other("heap bounds overflow"))?;
        self.base
            .compare_exchange(0, usize::MAX, Ordering::AcqRel, Ordering::Acquire)
            .map_err(|_| {
                io::Error::new(
                    io::ErrorKind::AlreadyExists,
                    "shared heap already installed",
                )
            })?;
        let _ = mapping.into_raw();
        self.next.store(base, Ordering::Relaxed);
        self.end.store(end, Ordering::Relaxed);
        self.base.store(base, Ordering::Release);
        Ok(())
    }

    pub fn contains(&self, pointer: *mut u8) -> bool {
        let base = self.base.load(Ordering::Acquire);
        base != 0
            && base != usize::MAX
            && pointer as usize >= base
            && (pointer as usize) < self.end.load(Ordering::Relaxed)
    }

    pub fn allocate(&self, layout: Layout) -> *mut u8 {
        if matches!(self.base.load(Ordering::Acquire), 0 | usize::MAX) {
            return ptr::null_mut();
        }
        let mut next = self.next.load(Ordering::Relaxed);
        loop {
            let Some(start) = next
                .checked_add(layout.align() - 1)
                .map(|value| value & !(layout.align() - 1))
            else {
                return ptr::null_mut();
            };
            let Some(end) = start.checked_add(layout.size().max(1)) else {
                return ptr::null_mut();
            };
            if end > self.end.load(Ordering::Relaxed) {
                return ptr::null_mut();
            }
            match self
                .next
                .compare_exchange_weak(next, end, Ordering::AcqRel, Ordering::Relaxed)
            {
                Ok(_) => return start as *mut u8,
                Err(observed) => next = observed,
            }
        }
    }
}

pub fn initialize(physical_base: usize) -> io::Result<()> {
    let base = physical_base
        .checked_sub(BYTES)
        .ok_or_else(|| io::Error::other("invalid physical window"))?;
    ARENA.install(Mapping::shared_at(base, BYTES, PageSize::Base)?)
}

/// The executable opts into this allocator. Manager and init never link it.
pub struct SharedAllocator;
unsafe impl GlobalAlloc for SharedAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if matches!(ARENA.base.load(Ordering::Acquire), 0 | usize::MAX) {
            unsafe { System.alloc(layout) }
        } else {
            ARENA.allocate(layout)
        }
    }

    unsafe fn dealloc(&self, pointer: *mut u8, layout: Layout) {
        if !ARENA.contains(pointer) {
            unsafe {
                System.dealloc(pointer, layout);
            }
        }
    }

    unsafe fn realloc(&self, pointer: *mut u8, layout: Layout, size: usize) -> *mut u8 {
        let Ok(new_layout) = Layout::from_size_align(size, layout.align()) else {
            return ptr::null_mut();
        };
        let result = unsafe { self.alloc(new_layout) };
        if !result.is_null() {
            unsafe {
                ptr::copy_nonoverlapping(pointer, result, layout.size().min(size));
                self.dealloc(pointer, layout);
            }
        }
        result
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn concurrent_aligned_allocations_never_overlap() {
        let arena = Arena::new();
        arena.install(Mapping::shared(65536).unwrap()).unwrap();
        std::thread::scope(|scope| {
            let host_threads: Vec<_> = (0..4)
                .map(|_| {
                    scope.spawn(|| {
                        (0..64)
                            .map(|_| {
                                let pointer =
                                    arena.allocate(Layout::from_size_align(16, 64).unwrap());
                                assert!(!pointer.is_null());
                                assert_eq!(pointer as usize & 63, 0);
                                pointer as usize
                            })
                            .collect::<Vec<_>>()
                    })
                })
                .collect();
            let mut addresses: Vec<_> = host_threads
                .into_iter()
                .flat_map(|host_thread| host_thread.join().unwrap())
                .collect();
            addresses.sort_unstable();
            assert!(addresses.windows(2).all(|pair| pair[1] - pair[0] >= 16));
        });
    }

    #[test]
    fn capacity_exhaustion_does_not_wrap_or_replace_live_memory() {
        let arena = Arena::new();
        arena.install(Mapping::shared(4096).unwrap()).unwrap();
        let layout = Layout::from_size_align(4096, 4096).unwrap();
        assert!(!arena.allocate(layout).is_null());
        assert!(arena.allocate(layout).is_null());
        assert!(arena.install(Mapping::shared(4096).unwrap()).is_err());
    }
}
