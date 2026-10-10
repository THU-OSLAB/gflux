//! VM-owned boot allocations, shared by seed and resident registries.
//! BSP-only construction; published objects have stable supervisor addresses.
use core::alloc::Layout;
use core::ptr::write_bytes;
use gflux_r0::layout::physical_pointer;

pub struct BootPool {
    next: u64,
    end: u64,
}
impl BootPool {
    pub fn new(start: u64, end: u64) -> Self {
        assert!(start < end);
        Self { next: start, end }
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
        assert!(end <= self.end, "VM boot resource pool exhausted");
        self.next = end;
        if zero {
            unsafe {
                write_bytes(physical_pointer::<u8>(start), 0, layout.size());
            }
        }
        start
    }
    pub fn value<T>(&mut self, value: T) -> &'static mut T {
        let pa = self.alloc(Layout::new::<T>(), false);
        let p = physical_pointer::<T>(pa);
        unsafe {
            p.write(value);
            &mut *p
        }
    }
    pub fn array<T>(&mut self, count: usize, mut init: impl FnMut(usize) -> T) -> &'static mut [T] {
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
        unsafe { core::slice::from_raw_parts_mut(p, count) }
    }
    pub fn next(&self) -> u64 {
        self.next
    }
}
