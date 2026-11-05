//! Load a GRUB-supplied Linux executable into its reserved guest arena.
//! This runs after bring-up probes, whose delegated-fault virtual window is
//! reused to read the Multiboot module. Linux entry is a separate boot phase.

use crate::abi::LinuxBootInfo;
use crate::mm::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};
use crate::mm::layout::{DIRECT_SIZE, LINUX_RAM_START, R3_DIRECT_BASE, physical_pointer};
use crate::mm::paging::{
    ACCESSED, ADDRESS_MASK, CACHE_DISABLE, DIRTY, HUGE, NO_EXECUTE as NX, PRESENT, USER, WRITABLE,
};
use crate::mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};
use crate::sync::SpinLock;
use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};

const PAGE_SIZE: u64 = 4096;
const HUGE_SIZE: u64 = 2 * 1024 * 1024;
const MODULE_MIN: u64 = 6 * 1024 * 1024;
const TABLE_START: u64 = 40 * 1024 * 1024;
// The module ends before TABLE_START and the ELF destination starts at
// LINUX_IMAGE_START. Use that reserved gap, including for larger RAM allocations.
const TABLE_END: u64 = LINUX_IMAGE_START;
const MULTIBOOT_MEMORY: u32 = 1 << 0;
const MULTIBOOT_MODULES: u32 = 1 << 3;
const MULTIBOOT_COMMAND_LINE: u32 = 1 << 2;
const MULTIBOOT_MEMORY_MAP: u32 = 1 << 6;

#[repr(C, align(4096))]
struct BootPage([LinuxBootInfo; crate::MAX_CPUS]);
#[unsafe(link_section = ".user_bss.boot_info")]
static mut BOOT_PAGE: BootPage = BootPage([LinuxBootInfo::new(); crate::MAX_CPUS]);
const _: () = assert!(size_of::<LinuxBootInfo>() * crate::MAX_CPUS <= PAGE_SIZE as usize);

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct MultibootPrefix {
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

pub(crate) fn requested_r3_memory(info: &MultibootPrefix) -> Result<Option<u64>, &'static str> {
    if info.flags & MULTIBOOT_COMMAND_LINE == 0 {
        return Ok(None);
    }
    let start = u64::from(info.command_line);
    if start >= 0x100000 {
        return Err("Multiboot command line outside low RAM");
    }
    let mut bytes = [0_u8; 256];
    let mut length = 0;
    while length < bytes.len() && start + (length as u64) < 0x100000 {
        let byte = unsafe { read_volatile(physical_pointer::<u8>(start + length as u64)) };
        if byte == 0 {
            break;
        }
        bytes[length] = byte;
        length += 1;
    }
    if length == bytes.len() || start + length as u64 == 0x100000 {
        return Err("Multiboot command line is not terminated");
    }
    let command = core::str::from_utf8(&bytes[..length]).map_err(|_| "non-UTF-8 command line")?;
    let Some(value) = command
        .split_ascii_whitespace()
        .find_map(|part| part.strip_prefix("gflux.r3_mem="))
    else {
        return Ok(None);
    };
    let (digits, multiplier) = if let Some(value) = value.strip_suffix('G') {
        (value, 1024_u64.pow(3))
    } else if let Some(value) = value.strip_suffix('M') {
        (value, 1024_u64.pow(2))
    } else {
        (value, 1)
    };
    let value = digits
        .parse::<u64>()
        .map_err(|_| "invalid gflux.r3_mem value")?
        .checked_mul(multiplier)
        .ok_or("gflux.r3_mem overflow")?;
    if value < 32 * 1024 * 1024
        || !value.is_multiple_of(HUGE_SIZE)
        || value > DIRECT_SIZE - crate::mm::MMIO_END
    {
        return Err("gflux.r3_mem must be at least 32 MiB and 2-MiB-aligned within the direct map");
    }
    Ok(Some(value))
}

/// The legacy mem_upper field stops at the first PCI hole; only E820 can
/// prove that a requested high-memory extent is backed by QEMU RAM.
pub(crate) fn select_high_ram(info_address: u32, flags: u32, requested: u64) -> Option<(u64, u64)> {
    if flags & MULTIBOOT_MEMORY_MAP == 0 {
        return None;
    }
    let header = u64::from(info_address);
    if header + 52 > 0x100000 {
        return None;
    }
    let length = unsafe { read_unaligned(physical_pointer::<u32>(header + 44)) } as u64;
    let start = unsafe { read_unaligned(physical_pointer::<u32>(header + 48)) } as u64;
    if length == 0 || length > 65536 || start >= 0x100000 || start + length > 0x100000 {
        return None;
    }
    let mut cursor = start;
    while cursor < start + length {
        if start + length - cursor < 24 {
            return None;
        }
        let size = unsafe { read_unaligned(physical_pointer::<u32>(cursor)) } as u64;
        let next = cursor + size + 4;
        if size < 20 || next > start + length {
            return None;
        }
        let base = unsafe { read_unaligned(physical_pointer::<u64>(cursor + 4)) };
        let bytes = unsafe { read_unaligned(physical_pointer::<u64>(cursor + 12)) };
        let kind = unsafe { read_unaligned(physical_pointer::<u32>(cursor + 20)) };
        if kind == 1
            && let Some(range) = crate::mm::layout::high_ram_range(base, bytes, requested)
        {
            return Some(range);
        }
        cursor = next;
    }
    None
}

unsafe extern "C" {
    static mut pd_table: u64;
}

/// All APs have left the low trampoline and installed high-half GDTs. Removing
/// this alias makes accidental physical-as-virtual r0 accesses fail visibly,
/// and frees the zero-page/runtime-header window for future process mappings.
pub fn retire_boot_identity() {
    let (text_flags, text_physical) =
        crate::mm::image::user_translation(crate::mm::layout::PROBE_START)
            .expect("probe text missing");
    let (data_flags, data_physical) =
        crate::mm::image::user_translation(crate::mm::layout::PROBE_START + HUGE_SIZE)
            .expect("probe data missing");
    assert_eq!(text_physical, crate::mm::layout::PROBE_PHYSICAL_START);
    assert_eq!(
        data_physical,
        crate::mm::layout::PROBE_PHYSICAL_START + HUGE_SIZE
    );
    assert_eq!(text_flags & (WRITABLE | NX), 0);
    assert_eq!(data_flags & (WRITABLE | NX), WRITABLE | NX);
    let mut gdt = crate::cpu::gdt::DescriptorTablePointer { limit: 0, base: 0 };
    let mut idt = crate::cpu::gdt::DescriptorTablePointer { limit: 0, base: 0 };
    unsafe {
        core::arch::asm!("sgdt [{}]", "sidt [{}]", in(reg) &mut gdt, in(reg) &mut idt,
            options(nostack, preserves_flags));
    }
    assert!(
        gdt.base >= crate::mm::layout::KERNEL_BASE && idt.base >= crate::mm::layout::KERNEL_BASE
    );
    verify_supervisor_mapping(crate::mm::layout::KERNEL_BASE, false, false);
    verify_supervisor_mapping(
        crate::mm::layout::KERNEL_BASE + crate::mm::layout::KERNEL_WINDOW - 1,
        false,
        false,
    );
    verify_supervisor_mapping(crate::mm::layout::DIRECT_BASE, true, false);
    verify_supervisor_mapping(
        crate::mm::layout::DIRECT_BASE + crate::mm::MMIO_END,
        true,
        false,
    );
    verify_supervisor_mapping(
        crate::mm::layout::DIRECT_BASE + crate::mm::MMIO_START,
        true,
        true,
    );
    unsafe { write_volatile(core::ptr::addr_of_mut!(pd_table), 0) };
    crate::mm::shootdown::synchronize_loader_mappings();
    let ip: u64;
    let sp: u64;
    unsafe {
        core::arch::asm!(
            "lea {}, [rip + 2f]", "2:", "mov {}, rsp",
            out(reg) ip, out(reg) sp, options(nomem, nostack, preserves_flags),
        );
    }
    assert!(ip >= crate::mm::layout::KERNEL_BASE && sp >= crate::mm::layout::KERNEL_BASE);
    assert_eq!(unsafe { read_volatile(core::ptr::addr_of!(pd_table)) }, 0);
    assert_eq!(crate::mm::tlb::current_root(), crate::mm::image::r0_root());
    crate::println!(
        "[gflux-monitor] high-half ready: ip={:#x} sp={:#x} cr3={:#x} low_boot_unmapped=true",
        ip,
        sp,
        crate::mm::image::r0_root(),
    );
}

fn verify_supervisor_mapping(address: u64, nx: bool, uncached: bool) {
    let mut table = crate::mm::image::r0_root();
    for shift in [39, 30, 21] {
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        assert!(entry & PRESENT != 0 && entry & USER == 0);
        if (shift == 30 && entry & HUGE != 0) || shift == 21 {
            assert!(entry & HUGE != 0);
            assert_eq!(entry & NX != 0, nx);
            assert_eq!(entry & CACHE_DISABLE != 0, uncached);
            return;
        }
        table = entry & ADDRESS_MASK;
    }
}

struct IdentityMapper {
    next_table: u64,
}

impl IdentityMapper {
    // Construct the distinct R3 mapping without creating a low identity alias
    // of its image/RAM. Only the pre-Linux boot probes use map_page_to below.
    unsafe fn map_r3_range(&mut self, start: u64, end: u64, flags: u64) {
        let mut physical = start;
        while physical < end {
            let address = R3_DIRECT_BASE + physical;
            let mut table = crate::mm::image::r0_root();
            for shift in [39, 30, 21] {
                let slot = unsafe {
                    physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize)
                };
                let mut entry = unsafe { read_volatile(slot) };
                if entry & PRESENT == 0 {
                    assert!(self.next_table + PAGE_SIZE <= TABLE_END);
                    let next = self.next_table;
                    self.next_table += PAGE_SIZE;
                    unsafe { write_bytes(physical_pointer::<u8>(next), 0, PAGE_SIZE as usize) };
                    entry = next | PRESENT | WRITABLE | USER;
                    unsafe { write_volatile(slot, entry) };
                }
                assert_eq!(entry & (PRESENT | USER | HUGE), PRESENT | USER);
                table = entry & ADDRESS_MASK;
            }
            unsafe {
                write_volatile(
                    physical_pointer::<u64>(table).add(((address >> 12) & 511) as usize),
                    physical | flags,
                )
            };
            physical += PAGE_SIZE;
        }
    }

    unsafe fn map_r3_huge_range(&mut self, start: u64, end: u64, flags: u64) {
        assert!(start.is_multiple_of(HUGE_SIZE) && end.is_multiple_of(HUGE_SIZE));
        let mut physical = start;
        while physical < end {
            let address = R3_DIRECT_BASE + physical;
            let mut table = crate::mm::image::r0_root();
            for shift in [39, 30] {
                let slot = unsafe {
                    physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize)
                };
                let mut entry = unsafe { read_volatile(slot) };
                if entry & PRESENT == 0 {
                    assert!(self.next_table + PAGE_SIZE <= TABLE_END);
                    let next = self.next_table;
                    self.next_table += PAGE_SIZE;
                    unsafe { write_bytes(physical_pointer::<u8>(next), 0, PAGE_SIZE as usize) };
                    entry = next | PRESENT | WRITABLE | USER;
                    unsafe { write_volatile(slot, entry) };
                }
                assert_eq!(entry & (PRESENT | USER | HUGE), PRESENT | USER);
                table = entry & ADDRESS_MASK;
            }
            let slot =
                unsafe { physical_pointer::<u64>(table).add(((address >> 21) & 511) as usize) };
            assert_eq!(unsafe { read_volatile(slot) }, 0);
            unsafe { write_volatile(slot, physical | flags | HUGE) };
            physical += HUGE_SIZE;
        }
    }

    unsafe fn map_page(&mut self, address: u64, flags: u64) {
        unsafe { self.map_page_to(address, address, flags) };
    }

    unsafe fn map_page_to(&mut self, address: u64, physical: u64, flags: u64) {
        assert!(address < 1024 * 1024 * 1024 && address.is_multiple_of(PAGE_SIZE));
        assert!(physical.is_multiple_of(PAGE_SIZE));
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
            let base = old & ADDRESS_MASK & !(HUGE_SIZE - 1);
            for index in 0..512 {
                let entry = if old & PRESENT != 0 {
                    (base + index * PAGE_SIZE) | (old & (PRESENT | WRITABLE | USER | NX))
                } else {
                    0
                };
                unsafe {
                    write_volatile(physical_pointer::<u64>(table).add(index as usize), entry)
                };
            }
            unsafe { write_volatile(directory, table | PRESENT | WRITABLE | USER) };
            table
        };
        let slot = ((address % HUGE_SIZE) / PAGE_SIZE) as usize;
        unsafe { write_volatile(physical_pointer::<u64>(table).add(slot), physical | flags) };
        assert_eq!(
            unsafe { read_volatile(physical_pointer::<u64>(table).add(slot)) },
            physical | flags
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
pub unsafe fn load_single(info_address: u32) -> Option<u64> {
    assert!((info_address as usize) < 0x100000 - size_of::<MultibootPrefix>());
    let info =
        unsafe { read_unaligned(physical_pointer::<MultibootPrefix>(u64::from(info_address))) };
    if info.flags & MULTIBOOT_MODULES == 0 || info.module_count == 0 {
        return None;
    }
    assert_eq!(info.module_count, 1, "expected one linux ELF module");
    assert!(info.flags & MULTIBOOT_MEMORY != 0);
    let memory_end = (u64::from(info.mem_upper) + 1024) * 1024;
    assert!(
        memory_end >= LINUX_IMAGE_END,
        "insufficient low RAM for Linux image arena"
    );
    let (pool_start, pool_end) = if let Some(requested) =
        requested_r3_memory(&info).expect("invalid gFlux R3 memory request")
    {
        select_high_ram(info_address, info.flags, requested)
            .expect("requested gFlux R3 memory is not backed by contiguous high RAM")
    } else {
        (
            LINUX_RAM_START,
            crate::mm::layout::linux_ram_end(info.mem_upper)
                .expect("no low RAM remains after the Linux image arena"),
        )
    };
    *SINGLE_BOOT.lock() = Some(SingleBoot {
        next_table: TABLE_START,
        pool_start,
        pool_end,
    });
    crate::println!(
        "[gflux-monitor] Linux RAM allocation: start={:#x} end={:#x} bytes={} boot_low_end={:#x}",
        pool_start,
        pool_end,
        pool_end - pool_start,
        memory_end,
    );
    assert!((info.modules as usize) < 0x100000 - size_of::<Module>());
    let module = unsafe { read_unaligned(physical_pointer::<Module>(u64::from(info.modules))) };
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
    crate::mm::shootdown::synchronize_loader_mappings();
    let source = unsafe {
        core::slice::from_raw_parts(physical_pointer::<u8>(start), (end - start) as usize)
    };
    let image = ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END)
        .expect("invalid Linux guest ELF");
    crate::boot::profile::mark("elf.parse.end");
    let mut segments = 0;
    for segment in image.segments() {
        crate::boot::profile::mark("elf.segment.begin");
        let destination = physical_pointer::<u8>(segment.physical_address);
        let data = image.segment_bytes(&segment);
        unsafe {
            let footprint = (segment.memory_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
            write_bytes(destination, 0, footprint as usize);
            copy_nonoverlapping(data.as_ptr(), destination, data.len());
        }
        crate::boot::profile::mark("elf.segment.copy.end");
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
            mapper.map_r3_range(
                segment.physical_address,
                segment.physical_address + segment.memory_size,
                flags,
            )
        };
        crate::boot::profile::mark("elf.segment.map.end");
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
        crate::boot::profile::mark("elf.segment.verify.end");
        segments += 1;
    }
    crate::mm::shootdown::synchronize_loader_mappings();
    assert_eq!(
        unsafe { read_volatile(core::ptr::addr_of!(pd_table)) } & USER,
        0
    );
    crate::println!(
        "[gflux-monitor] Linux ELF loaded: entry={:#x} segments={} copy_and_bss_verified=true",
        image.entry(),
        segments
    );
    SINGLE_BOOT.lock().as_mut().unwrap().next_table = mapper.next_table;
    Some(image.entry())
}

// Clone only the R3 half of the template into its typed reserve. The R0
// supervisor half remains borrowed and never gets a writable R3 table view.
unsafe fn clone_r3_table(source: u64, level: u32, next: &mut u64, end: u64) -> u64 {
    assert!(*next + PAGE_SIZE <= end, "bootstrap PT reserve exhausted");
    let table = *next;
    *next += PAGE_SIZE;
    unsafe {
        copy_nonoverlapping(
            physical_pointer::<u64>(source),
            physical_pointer::<u64>(table),
            512,
        );
        if level > 1 {
            for index in 0..512 {
                let slot = physical_pointer::<u64>(table).add(index);
                let entry = read_volatile(slot);
                if entry & PRESENT != 0 && entry & HUGE == 0 {
                    let child = clone_r3_table(entry & ADDRESS_MASK, level - 1, next, end);
                    write_volatile(slot, child | (entry & !ADDRESS_MASK));
                }
            }
        }
    }
    table
}

pub unsafe fn prepare_runtime(entry: u64, cpu_mask: u64) -> u64 {
    let cpu_count = cpu_mask.count_ones();
    assert!(cpu_count > 0 && cpu_count as usize <= crate::MAX_CPUS);
    let SingleBoot {
        next_table,
        pool_start,
        pool_end,
    } = SINGLE_BOOT.lock().take().expect("single image not loaded");
    assert!(pool_end > pool_start);
    let mut mapper = IdentityMapper { next_table };
    assert!(mapper.next_table >= TABLE_START);
    unsafe {
        if pool_start >= crate::mm::MMIO_END {
            mapper.map_r3_huge_range(pool_start, pool_end, PRESENT | WRITABLE | USER | NX);
        } else {
            mapper.map_r3_range(pool_start, pool_end, PRESENT | WRITABLE | USER | NX);
        }
    }
    let mut info = LinuxBootInfo {
        tsc_hz: crate::cpu::tsc_hz(),
        cpu_count,
        memory_start: pool_start,
        memory_size: pool_end - pool_start,
        ..LinuxBootInfo::new()
    };
    // Bootstrap reserve is a resource-policy fraction of the instance RAM allocation,
    // not another fixed physical arena. The remaining pages stay Linux data.
    info.pt_size = (info.memory_size / 16) & !(PAGE_SIZE - 1);
    info.pt_start = info.memory_start + info.memory_size - info.pt_size;
    info.pt_bootstrap_pages = 1 + ((VMALLOC_END - VMALLOC_START) >> PGD_SHIFT);
    assert!(info.pt_size > info.pt_bootstrap_pages * PAGE_SIZE);
    unsafe {
        // Initialize only the root and the vmalloc bootstrap directories.
        // Cloned tables are filled by copy; unused PT reserve and ordinary
        // RAM stay untouched until Linux allocates and initializes them.
        write_bytes(
            physical_pointer::<u8>(info.pt_start),
            0,
            (info.pt_bootstrap_pages * PAGE_SIZE) as usize,
        );
        let root = physical_pointer::<u64>(info.pt_start);
        let first = (crate::mm::USER_END >> PGD_SHIFT) as usize;
        /* The kernel root keeps a supervisor-only low MMIO alias for boot
         * and devices. Linux's private root must not inherit any low slot.
         */
        for index in 0..first {
            assert_eq!(read_volatile(root.add(index)), 0);
        }
        copy_nonoverlapping(
            physical_pointer::<u64>(crate::mm::image::r0_root()).add(first),
            root.add(first),
            512 - first,
        );
        for (offset, index) in
            ((VMALLOC_START >> PGD_SHIFT)..(VMALLOC_END >> PGD_SHIFT)).enumerate()
        {
            write_volatile(
                root.add(index as usize),
                (info.pt_start + (offset as u64 + 1) * PAGE_SIZE)
                    | PRESENT
                    | WRITABLE
                    | USER
                    | ACCESSED
                    | DIRTY,
            );
        }
        let mut next = info.pt_start + info.pt_bootstrap_pages * PAGE_SIZE;
        for index in first..256 {
            if ((VMALLOC_START >> PGD_SHIFT)..(VMALLOC_END >> PGD_SHIFT)).contains(&(index as u64))
            {
                continue;
            }
            let entry = read_volatile(root.add(index));
            if entry & PRESENT != 0 {
                let child = clone_r3_table(
                    entry & ADDRESS_MASK,
                    3,
                    &mut next,
                    info.pt_start + info.pt_size,
                );
                write_volatile(root.add(index), child | (entry & !ADDRESS_MASK));
            }
        }
        info.pt_bootstrap_pages = (next - info.pt_start) / PAGE_SIZE;
    }

    assert!(info.tsc_hz != 0, "TSC calibration failed");
    if let Some((seconds, tsc)) = crate::io::rtc::boot_sample(info.tsc_hz) {
        info.rtc_seconds = seconds;
        info.rtc_tsc = tsc;
        crate::println!(
            "[gflux-monitor] boot RTC: unix_seconds={} resolution=1s",
            seconds
        );
    } else {
        crate::println!("[gflux-monitor] boot RTC unavailable; realtime starts at epoch");
    }
    crate::sidecar::timer::enable_linux_timers(info.tsc_hz);
    let pointer = unsafe { core::ptr::addr_of_mut!(BOOT_PAGE.0).cast::<LinuxBootInfo>() };
    unsafe {
        for cpu_id in 0..cpu_count {
            pointer
                .add(cpu_id as usize)
                .write(LinuxBootInfo { cpu_id, ..info });
        }
        mapper.map_page_to(
            pointer as u64,
            crate::mm::layout::probe_physical(pointer as u64),
            PRESENT | USER | NX,
        );
    }
    crate::mm::shootdown::synchronize_loader_mappings();
    let memory = crate::instance::InstanceMemory::private(entry, &info);
    let instance = crate::instance::Instance::new(
        crate::abi::instance::InstanceId::from_index(0),
        memory,
        cpu_mask,
        crate::io::console::diagnostic_output(),
    );
    crate::instance::publish(crate::instance::Runtime::single(instance));
    pointer as u64
}

struct SingleBoot {
    next_table: u64,
    pool_start: u64,
    pool_end: u64,
}
static SINGLE_BOOT: SpinLock<Option<SingleBoot>> = SpinLock::new(None);
