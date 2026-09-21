//! Load a GRUB-supplied Linux executable into its reserved guest arena.
//! This runs after bring-up probes, whose delegated-fault virtual window is
//! reused to read the Multiboot module. Linux entry is a separate boot phase.

use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};
use gflux_r0::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};

const PAGE_SIZE: u64 = 4096;
const HUGE_SIZE: u64 = 2 * 1024 * 1024;
const MODULE_MIN: u64 = 6 * 1024 * 1024;
const TABLE_START: u64 = 40 * 1024 * 1024;
const TABLE_END: u64 = 42 * 1024 * 1024;
const PRESENT: u64 = 1;
const WRITABLE: u64 = 1 << 1;
const USER: u64 = 1 << 2;
const HUGE: u64 = 1 << 7;
const NX: u64 = 1 << 63;
const ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
const MULTIBOOT_MEMORY: u32 = 1 << 0;
const MULTIBOOT_MODULES: u32 = 1 << 3;

#[repr(C)]
#[derive(Clone, Copy)]
struct MultibootPrefix {
    flags: u32,
    mem_lower: u32,
    mem_upper: u32,
    boot_device: u32,
    command_line: u32,
    module_count: u32,
    modules: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct Module {
    start: u32,
    end: u32,
    command_line: u32,
    reserved: u32,
}

unsafe extern "C" {
    static mut pd_table: u64;
}

struct IdentityMapper {
    next_table: u64,
}

impl IdentityMapper {
    unsafe fn map_page(&mut self, address: u64, flags: u64) {
        assert!(address < 1024 * 1024 * 1024 && address.is_multiple_of(PAGE_SIZE));
        let directory =
            unsafe { core::ptr::addr_of_mut!(pd_table).add((address / HUGE_SIZE) as usize) };
        let old = unsafe { read_volatile(directory) };
        let table = if old & PRESENT != 0 && old & HUGE == 0 {
            old & ADDRESS_MASK
        } else {
            assert!(
                self.next_table + PAGE_SIZE <= TABLE_END,
                "Linux loader page-table arena exhausted"
            );
            let table = self.next_table;
            self.next_table += PAGE_SIZE;
            let base = address & !(HUGE_SIZE - 1);
            for index in 0..512 {
                let entry = if old & PRESENT != 0 {
                    (base + index * PAGE_SIZE) | (old & (PRESENT | WRITABLE | USER | NX))
                } else {
                    0
                };
                unsafe { write_volatile((table as *mut u64).add(index as usize), entry) };
            }
            unsafe { write_volatile(directory, table | PRESENT | WRITABLE | USER) };
            table
        };
        let slot = ((address % HUGE_SIZE) / PAGE_SIZE) as usize;
        unsafe { write_volatile((table as *mut u64).add(slot), address | flags) };
        assert_eq!(
            unsafe { read_volatile((table as *const u64).add(slot)) },
            address | flags
        );
    }

    unsafe fn map_range(&mut self, start: u64, end: u64, flags: u64) {
        let mut page = start & !(PAGE_SIZE - 1);
        while page < end {
            unsafe { self.map_page(page, flags) };
            page += PAGE_SIZE;
        }
    }
}

/// Multiboot metadata itself is bootloader-owned and lives below the kernel.
/// Every module and ELF destination is bounded before being dereferenced.
pub unsafe fn load_multiboot_module(info_address: u32) -> Option<u64> {
    assert!((info_address as usize) < 0x100000 - size_of::<MultibootPrefix>());
    let info = unsafe { read_unaligned(info_address as *const MultibootPrefix) };
    if info.flags & MULTIBOOT_MODULES == 0 || info.module_count == 0 {
        return None;
    }
    assert_eq!(info.module_count, 1, "expected one gflux-r3 ELF module");
    assert!(info.flags & MULTIBOOT_MEMORY != 0);
    let memory_end = (u64::from(info.mem_upper) + 1024) * 1024;
    assert!(
        memory_end >= LINUX_IMAGE_END,
        "insufficient low RAM for Linux image arena"
    );
    assert!((info.modules as usize) < 0x100000 - size_of::<Module>());
    let module = unsafe { read_unaligned(info.modules as *const Module) };
    let start = u64::from(module.start);
    let end = u64::from(module.end);
    assert!(
        start >= MODULE_MIN && end > start && end <= TABLE_START,
        "Linux module overlaps reserved memory"
    );

    let mut mapper = IdentityMapper {
        next_table: TABLE_START,
    };
    // Revoke the entire probe alias window, not just the module's portion:
    // those aliases can otherwise still write the physical Linux image arena.
    // Every AP must acknowledge the revocation before destination bytes change.
    unsafe { mapper.map_range(MODULE_MIN, TABLE_START, PRESENT | NX) };
    super::smp::synchronize_loader_mappings();
    let source = unsafe { core::slice::from_raw_parts(start as *const u8, (end - start) as usize) };
    let image = ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END)
        .expect("invalid Linux guest ELF");
    let mut segments = 0;
    for segment in image.segments() {
        let destination = segment.physical_address as *mut u8;
        let data = image.segment_bytes(&segment);
        unsafe {
            let footprint = (segment.memory_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
            write_bytes(destination, 0, footprint as usize);
            copy_nonoverlapping(data.as_ptr(), destination, data.len());
        }
        let flags = PRESENT
            | USER
            | if segment.flags & PF_WRITE != 0 {
                WRITABLE
            } else {
                0
            }
            | if segment.flags & PF_EXECUTE == 0 {
                NX
            } else {
                0
            };
        unsafe {
            mapper.map_range(
                segment.physical_address,
                segment.physical_address + segment.memory_size,
                flags,
            )
        };
        let copied = unsafe { core::slice::from_raw_parts(destination, data.len()) };
        assert_eq!(copied, data, "Linux load copy verification failed");
        let bss = unsafe {
            core::slice::from_raw_parts(
                destination.add(data.len()),
                segment.memory_size as usize - data.len(),
            )
        };
        assert!(
            bss.iter().all(|byte| *byte == 0),
            "Linux BSS was not zeroed"
        );
        segments += 1;
    }
    super::smp::synchronize_loader_mappings();
    assert_eq!(
        unsafe { read_volatile(core::ptr::addr_of!(pd_table)) } & USER,
        0
    );
    crate::println!(
        "[gflux-r0] Linux ELF loaded: entry={:#x} segments={} copy_and_bss_verified=true",
        image.entry(),
        segments
    );
    crate::println!("[gflux-r0] Linux handoff pending: runtime boot adapter required");
    Some(image.entry())
}
