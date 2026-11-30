//! Published geometry is immutable. Only adoption of the kernel root changes.
use core::sync::atomic::{AtomicBool, Ordering};

use gflux_abi::elf::{LINUX_IMAGE_END, LINUX_IMAGE_START};

use self::layout::PAGE;
use super::image::ImageSeed;
use super::image::pages::ImagePages;
use crate::mm::layout::{GUEST_DIRECT_BASE, LINUX_SHARED_START};

// Offsets are ABI layout, not allocation policy. Keep the complete private
// bootstrap layout beside the object that validates its address ranges.
pub(crate) mod layout {
    pub const PAGE: u64 = crate::mm::layout::PAGE_SIZE;
    pub const HUGE: u64 = crate::mm::layout::PMD_SIZE;
    pub const SECTION: u64 = 256 * 1024 * 1024;
    pub const INFO_OFFSET: u64 = 60 * 1024 * 1024;
    pub const STACK_OFFSET: u64 = 62 * 1024 * 1024;
    pub const STACK_SIZE: u64 = 16 * 1024;
}

pub(crate) struct InstanceMemory {
    bias: u64,
    size: u64,
    seed: Option<&'static ImageSeed>,
    entry: u64,
    ram_start: u64,
    ram_end: u64,
    pt_start: u64,
    pt_size: u64,
    bootstrap_root: u64,
    adopted: AtomicBool,
    image_pages: ImagePages,
}

impl InstanceMemory {
    pub(crate) fn shared(bias: u64, size: u64, seed: &'static ImageSeed) -> Self {
        let ram_end = bias.checked_add(size).expect("instance range overflow");
        let ram_start = bias + LINUX_IMAGE_END;
        let pt_size = ((ram_end - ram_start) / 16) & !(PAGE - 1);
        let pt_start = ram_end - pt_size;
        Self {
            bias,
            size,
            seed: Some(seed),
            entry: seed.entry,
            ram_start,
            ram_end,
            pt_start,
            pt_size,
            bootstrap_root: pt_start,
            adopted: AtomicBool::new(false),
            image_pages: ImagePages::new(),
        }
    }

    pub(crate) fn private(entry: u64, info: &gflux_abi::uos::boot::BootInfo) -> Self {
        Self {
            bias: 0,
            size: LINUX_IMAGE_END,
            seed: None,
            entry,
            ram_start: info.memory_start,
            ram_end: info.memory_start + info.memory_size,
            pt_start: info.pt_start,
            pt_size: info.pt_size,
            bootstrap_root: crate::mm::translation::host_root(),
            adopted: AtomicBool::new(false),
            image_pages: ImagePages::new(),
        }
    }

    pub(crate) fn bias(&self) -> u64 {
        self.bias
    }

    pub(crate) fn image_pages(&self) -> &ImagePages {
        &self.image_pages
    }

    pub(crate) fn size(&self) -> u64 {
        self.size
    }

    pub(crate) fn seed(&self) -> Option<&'static ImageSeed> {
        self.seed
    }

    pub(crate) fn entry(&self) -> u64 {
        self.entry
    }

    pub(crate) fn root(&self) -> u64 {
        if self.adopted.load(Ordering::Acquire) {
            self.pt_start
        } else {
            self.bootstrap_root
        }
    }

    pub(crate) fn pt_frame(&self, frame: u64) -> bool {
        frame.is_multiple_of(PAGE) && frame >= self.pt_start && frame - self.pt_start < self.pt_size
    }

    pub(crate) fn adopt(&self, root: u64) -> bool {
        root == self.pt_start
            && self
                .adopted
                .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
    }

    pub(crate) fn shared_span(&self, address: u64, end: u64) -> bool {
        if self.seed.is_some() {
            (address >= LINUX_SHARED_START && end <= GUEST_DIRECT_BASE + self.size)
                || (address >= crate::instance::image::CACHE_VA
                    && end <= crate::instance::image::CACHE_VA + PAGE)
        } else {
            (self.ram_start == LINUX_IMAGE_END
                && address >= LINUX_SHARED_START
                && end <= GUEST_DIRECT_BASE + self.ram_end)
                || (address >= LINUX_SHARED_START && end <= GUEST_DIRECT_BASE + LINUX_IMAGE_END)
                || (address >= GUEST_DIRECT_BASE + self.ram_start
                    && end <= GUEST_DIRECT_BASE + self.ram_end)
        }
    }

    pub(crate) fn owns_ram_page(&self, physical: u64) -> bool {
        let image_start = self.bias + LINUX_IMAGE_START;
        let image_end = self.bias + LINUX_IMAGE_END;
        physical.is_multiple_of(PAGE)
            && !self.pt_frame(physical)
            && ((physical >= image_start && physical < image_end)
                || (physical >= self.ram_start && physical < self.ram_end))
    }

    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    pub(crate) fn physical_span(&self, address: u64, end: u64) -> bool {
        if let Some(seed) = self.seed {
            (address >= self.bias + LINUX_IMAGE_START && end <= self.bias + self.size)
                || seed.contains(address, end)
        } else {
            (address >= LINUX_IMAGE_START && end <= LINUX_IMAGE_END)
                || (address >= self.ram_start && end <= self.ram_end)
        }
    }
}
