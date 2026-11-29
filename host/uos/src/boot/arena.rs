//! Boot-time allocations, shared by seed and resident registries.
//! BSP-only construction; published objects have stable supervisor addresses.
use crate::mm::layout::physical_pointer;
use core::alloc::Layout;
use core::ptr::write_bytes;

pub struct BootArena {
    start: u64,
    next: u64,
    end: u64,
}

impl BootArena {
    /// # Safety
    /// The BSP must exclusively own this backed range, which stays pinned
    /// for the entire host lifetime. Published allocations are never reclaimed.
    pub unsafe fn new(start: u64, end: u64) -> Self {
        assert!(start < end);
        Self {
            start,
            next: start,
            end,
        }
    }

    pub fn alloc(&mut self, layout: Layout, zero: bool) -> u64 {
        let align = layout.align() as u64;
        let start = self
            .next
            .checked_add(align - 1)
            .expect("boot alignment overflow")
            & !(align - 1);
        let end = start
            .checked_add(layout.size() as u64)
            .expect("boot allocation overflow");
        assert!(end <= self.end, "boot arena exhausted");
        self.next = end;
        if zero {
            unsafe {
                write_bytes(physical_pointer::<u8>(start), 0, layout.size());
            }
        }
        start
    }

    pub fn value<T>(&mut self, value: T) -> &'static T {
        let pa = self.alloc(Layout::new::<T>(), false);
        let p = physical_pointer::<T>(pa);
        unsafe {
            p.write(value);
            &*p
        }
    }

    pub fn array<T>(&mut self, count: usize, mut init: impl FnMut(usize) -> T) -> &'static [T] {
        let pa = self.alloc(
            Layout::array::<T>(count).expect("boot array overflow"),
            false,
        );
        let p = physical_pointer::<T>(pa);
        for i in 0..count {
            unsafe {
                p.add(i).write(init(i));
            }
        }
        unsafe { core::slice::from_raw_parts(p, count) }
    }

    pub fn freeze(self) -> ArenaBacking {
        ArenaBacking {
            start: self.start,
            end: self.end,
        }
    }
}

/// Ownership record for pinned boot storage; this is not a reclaiming allocator.
pub(crate) struct ArenaBacking {
    start: u64,
    end: u64,
}

impl ArenaBacking {
    pub(crate) fn contains<T>(&self, items: &[T]) -> bool {
        let start = items.as_ptr() as u64;
        let lower = crate::mm::layout::direct_address(self.start);
        let upper = crate::mm::layout::DIRECT_BASE + self.end;
        start >= lower
            && start
                .checked_add(core::mem::size_of_val(items) as u64)
                .is_some_and(|end| end <= upper)
    }
}
