//! Checked task-stack placement for Linux exceptions; no per-CPU return slot
//! remains live while Linux resolves a fault or sleeps.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use gflux_r0::guest_context::{ExceptionRegistration, GuestContext};

pub struct Registration {
    ready: AtomicBool,
    words: [AtomicU64; 8],
}

impl Registration {
    pub const fn new() -> Self {
        Self {
            ready: AtomicBool::new(false),
            words: [const { AtomicU64::new(0) }; 8],
        }
    }

    pub fn clear(&self) {
        self.ready.store(false, Ordering::Release);
    }

    pub fn register(&self, address: u64) -> i64 {
        let mut config = ExceptionRegistration::empty();
        let bytes = unsafe {
            core::slice::from_raw_parts_mut(
                core::ptr::addr_of_mut!(config).cast(),
                size_of::<ExceptionRegistration>(),
            )
        };
        if !super::image::copy_from_kernel_buffer(address, bytes)
            || !config.valid_layout()
            || !super::image::user_range(config.handler, 1, false, true)
            || !super::image::user_range(
                config.stack_top_pointer,
                size_of::<u64>() as u64,
                false,
                false,
            )
            || !super::image::user_range(config.in_kernel_pointer, 1, false, false)
        {
            return -22;
        }
        let words = [
            config.version,
            config.size,
            config.handler,
            config.stack_top_pointer,
            config.in_kernel_pointer,
            config.stack_bytes,
            config.top_gap,
            config.user_regs_bytes,
        ];
        for (slot, value) in self.words.iter().zip(words) {
            slot.store(value, Ordering::Relaxed);
        }
        self.ready.store(true, Ordering::Release);
        0
    }

    pub fn load(&self) -> Option<ExceptionRegistration> {
        if !self.ready.load(Ordering::Acquire) {
            return None;
        }
        let words = self
            .words
            .each_ref()
            .map(|word| word.load(Ordering::Relaxed));
        Some(ExceptionRegistration {
            version: words[0],
            size: words[1],
            handler: words[2],
            stack_top_pointer: words[3],
            in_kernel_pointer: words[4],
            stack_bytes: words[5],
            top_gap: words[6],
            user_regs_bytes: words[7],
        })
    }
}

pub fn read_stack_state(config: &ExceptionRegistration) -> Option<(u64, bool)> {
    let mut top = [0_u8; size_of::<u64>()];
    let mut mode = [0_u8; 1];
    if !super::image::copy_from_kernel_buffer(config.stack_top_pointer, &mut top)
        || !super::image::copy_from_kernel_buffer(config.in_kernel_pointer, &mut mode)
        || mode[0] > 1
    {
        return None;
    }
    Some((u64::from_le_bytes(top), mode[0] != 0))
}

pub fn read_context(address: u64) -> Option<GuestContext> {
    let mut context = GuestContext::empty();
    let bytes = unsafe {
        core::slice::from_raw_parts_mut(
            core::ptr::addr_of_mut!(context).cast(),
            size_of::<GuestContext>(),
        )
    };
    super::image::copy_from_kernel_buffer(address, bytes).then_some(context)
}

pub fn write_context(address: u64, context: &GuestContext) -> bool {
    let bytes = unsafe {
        core::slice::from_raw_parts(
            core::ptr::from_ref(context).cast(),
            size_of::<GuestContext>(),
        )
    };
    super::image::copy_to_kernel_buffer(address, bytes)
}
