//! Load a GRUB-supplied Linux executable into its reserved guest arena.
//! This runs after bring-up probes, whose delegated-fault virtual window is
//! reused to read the Multiboot module. Linux entry is a separate boot phase.

use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};
use core::sync::atomic::{AtomicU64, Ordering};
use gflux_r0::abi::LinuxBootInfo;
use gflux_r0::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};
use gflux_r0::layout::{
    DIRECT_SIZE, LINUX_RAM_START, LINUX_SHARED_START, R3_DIRECT_BASE, kernel_physical,
    physical_pointer,
};
use gflux_r0::mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};

const PAGE_SIZE: u64 = 4096;
const HUGE_SIZE: u64 = 2 * 1024 * 1024;
const MODULE_MIN: u64 = 6 * 1024 * 1024;
const TABLE_START: u64 = 40 * 1024 * 1024;
// The module ends before TABLE_START and the ELF destination starts at
// LINUX_IMAGE_START. Use that reserved gap, including for larger RAM allocations.
const TABLE_END: u64 = LINUX_IMAGE_START;
const PRESENT: u64 = 1;
const WRITABLE: u64 = 1 << 1;
const USER: u64 = 1 << 2;
const CACHE_DISABLE: u64 = 1 << 4;
const ACCESSED: u64 = 1 << 5;
const DIRTY: u64 = 1 << 6;
const HUGE: u64 = 1 << 7;
const NX: u64 = 1 << 63;
const ADDRESS_MASK: u64 = 0x000f_ffff_ffff_f000;
const MULTIBOOT_MEMORY: u32 = 1 << 0;
const MULTIBOOT_MODULES: u32 = 1 << 3;
const MULTIBOOT_COMMAND_LINE: u32 = 1 << 2;
const MULTIBOOT_MEMORY_MAP: u32 = 1 << 6;
static NEXT_TABLE: AtomicU64 = AtomicU64::new(0);
static POOL_START: AtomicU64 = AtomicU64::new(0);
static POOL_END: AtomicU64 = AtomicU64::new(0);
static NATIVE_ROOT: AtomicU64 = AtomicU64::new(0);
static PT_START: AtomicU64 = AtomicU64::new(0);
static PT_SIZE: AtomicU64 = AtomicU64::new(0);

#[repr(C, align(4096))]
struct BootPage([LinuxBootInfo; crate::MAX_CPUS]);
#[unsafe(link_section = ".user_bss.boot_info")]
static mut BOOT_PAGE: BootPage = BootPage([LinuxBootInfo::new(); crate::MAX_CPUS]);
const _: () = assert!(size_of::<LinuxBootInfo>() * crate::MAX_CPUS <= PAGE_SIZE as usize);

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

fn requested_r3_memory(info: &MultibootPrefix) -> Result<Option<u64>, &'static str> {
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
        || value > DIRECT_SIZE - gflux_r0::mm::MMIO_END
    {
        return Err("gflux.r3_mem must be at least 32 MiB and 2-MiB-aligned within the direct map");
    }
    Ok(Some(value))
}

/// The legacy mem_upper field stops at the first PCI hole; only E820 can
/// prove that a requested high-memory extent is backed by QEMU RAM.
fn select_high_ram(info_address: u32, flags: u32, requested: u64) -> Option<(u64, u64)> {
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
            && let Some(range) = gflux_r0::layout::high_ram_range(base, bytes, requested)
        {
            return Some(range);
        }
        cursor = next;
    }
    None
}

unsafe extern "C" {
    static mut pd_table: u64;
    static mut pml4_table: u64;
}

/// All APs have left the low trampoline and installed high-half GDTs. Removing
/// this alias makes accidental physical-as-virtual r0 accesses fail visibly,
/// and frees the zero-page/runtime-header window for future process mappings.
pub fn retire_boot_identity() {
    let (text_flags, text_physical) =
        user_translation(gflux_r0::layout::PROBE_START).expect("probe text missing");
    let (data_flags, data_physical) =
        user_translation(gflux_r0::layout::PROBE_START + HUGE_SIZE).expect("probe data missing");
    assert_eq!(text_physical, gflux_r0::layout::PROBE_PHYSICAL_START);
    assert_eq!(
        data_physical,
        gflux_r0::layout::PROBE_PHYSICAL_START + HUGE_SIZE
    );
    assert_eq!(text_flags & (WRITABLE | NX), 0);
    assert_eq!(data_flags & (WRITABLE | NX), WRITABLE | NX);
    let mut gdt = crate::DescriptorTablePointer { limit: 0, base: 0 };
    let mut idt = crate::DescriptorTablePointer { limit: 0, base: 0 };
    unsafe {
        core::arch::asm!("sgdt [{}]", "sidt [{}]", in(reg) &mut gdt, in(reg) &mut idt,
            options(nostack, preserves_flags));
    }
    assert!(gdt.base >= gflux_r0::layout::KERNEL_BASE && idt.base >= gflux_r0::layout::KERNEL_BASE);
    verify_supervisor_mapping(gflux_r0::layout::KERNEL_BASE, false, false);
    verify_supervisor_mapping(
        gflux_r0::layout::KERNEL_BASE + gflux_r0::layout::KERNEL_WINDOW - 1,
        false,
        false,
    );
    verify_supervisor_mapping(gflux_r0::layout::DIRECT_BASE, true, false);
    verify_supervisor_mapping(
        gflux_r0::layout::DIRECT_BASE + gflux_r0::mm::MMIO_END,
        true,
        false,
    );
    verify_supervisor_mapping(
        gflux_r0::layout::DIRECT_BASE + gflux_r0::mm::MMIO_START,
        true,
        true,
    );
    unsafe { write_volatile(core::ptr::addr_of_mut!(pd_table), 0) };
    crate::smp::synchronize_loader_mappings();
    let ip: u64;
    let sp: u64;
    unsafe {
        core::arch::asm!(
            "lea {}, [rip + 2f]", "2:", "mov {}, rsp",
            out(reg) ip, out(reg) sp, options(nomem, nostack, preserves_flags),
        );
    }
    assert!(ip >= gflux_r0::layout::KERNEL_BASE && sp >= gflux_r0::layout::KERNEL_BASE);
    assert_eq!(unsafe { read_volatile(core::ptr::addr_of!(pd_table)) }, 0);
    assert_eq!(crate::tlb::current_root(), kernel_root());
    crate::println!(
        "[gflux-r0] high-half ready: ip={:#x} sp={:#x} cr3={:#x} low_boot_unmapped=true",
        ip,
        sp,
        kernel_root(),
    );
}

fn verify_supervisor_mapping(address: u64, nx: bool, uncached: bool) {
    let mut table = kernel_root();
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
            let mut table = kernel_root();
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
            let mut table = kernel_root();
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
pub unsafe fn load_multiboot_module(info_address: u32) -> Option<u64> {
    if let Some(entry) = unsafe {
        crate::instance::load(
            crate::smp::online_mask() & !(1 << crate::lapic::LocalApic::current().id()),
        )
    } {
        return Some(entry);
    }
    assert!((info_address as usize) < 0x100000 - size_of::<MultibootPrefix>());
    let info =
        unsafe { read_unaligned(physical_pointer::<MultibootPrefix>(u64::from(info_address))) };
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
    let (pool_start, pool_end) = if let Some(requested) =
        requested_r3_memory(&info).expect("invalid gFlux R3 memory request")
    {
        select_high_ram(info_address, info.flags, requested)
            .expect("requested gFlux R3 memory is not backed by contiguous high RAM")
    } else {
        (
            LINUX_RAM_START,
            gflux_r0::layout::linux_ram_end(info.mem_upper)
                .expect("no low RAM remains after the Linux image arena"),
        )
    };
    POOL_START.store(pool_start, Ordering::Release);
    POOL_END.store(pool_end, Ordering::Release);
    crate::println!(
        "[gflux-r0] Linux RAM allocation: start={:#x} end={:#x} bytes={} boot_low_end={:#x}",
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
    crate::smp::synchronize_loader_mappings();
    let source = unsafe {
        core::slice::from_raw_parts(physical_pointer::<u8>(start), (end - start) as usize)
    };
    let image = ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END)
        .expect("invalid Linux guest ELF");
    crate::boot_profile::mark("elf.parse.end");
    let mut segments = 0;
    for segment in image.segments() {
        crate::boot_profile::mark("elf.segment.begin");
        let destination = physical_pointer::<u8>(segment.physical_address);
        let data = image.segment_bytes(&segment);
        unsafe {
            let footprint = (segment.memory_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
            write_bytes(destination, 0, footprint as usize);
            copy_nonoverlapping(data.as_ptr(), destination, data.len());
        }
        crate::boot_profile::mark("elf.segment.copy.end");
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
        crate::boot_profile::mark("elf.segment.map.end");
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
        crate::boot_profile::mark("elf.segment.verify.end");
        segments += 1;
    }
    crate::smp::synchronize_loader_mappings();
    assert_eq!(
        unsafe { read_volatile(core::ptr::addr_of!(pd_table)) } & USER,
        0
    );
    crate::println!(
        "[gflux-r0] Linux ELF loaded: entry={:#x} segments={} copy_and_bss_verified=true",
        image.entry(),
        segments
    );
    NEXT_TABLE.store(mapper.next_table, Ordering::Release);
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

pub unsafe fn prepare_runtime(cpu_count: u32) -> u64 {
    assert!(cpu_count > 0 && cpu_count as usize <= crate::MAX_CPUS);
    let pool_end = POOL_END.load(Ordering::Acquire);
    let pool_start = POOL_START.load(Ordering::Acquire);
    assert!(pool_end > pool_start);
    let mut mapper = IdentityMapper {
        next_table: NEXT_TABLE.load(Ordering::Acquire),
    };
    assert!(mapper.next_table >= TABLE_START);
    unsafe {
        if pool_start >= gflux_r0::mm::MMIO_END {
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
        let first = (gflux_r0::mm::USER_END >> PGD_SHIFT) as usize;
        /* The kernel root keeps a supervisor-only low MMIO alias for boot
         * and devices. Linux's private root must not inherit any low slot.
         */
        for index in 0..first {
            assert_eq!(read_volatile(root.add(index)), 0);
        }
        copy_nonoverlapping(
            physical_pointer::<u64>(kernel_root()).add(first),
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
    PT_SIZE.store(info.pt_size, Ordering::Relaxed);
    PT_START.store(info.pt_start, Ordering::Release);
    assert!(info.tsc_hz != 0, "TSC calibration failed");
    if let Some((seconds, tsc)) = crate::rtc::boot_sample(info.tsc_hz) {
        info.rtc_seconds = seconds;
        info.rtc_tsc = tsc;
        crate::println!(
            "[gflux-r0] boot RTC: unix_seconds={} resolution=1s",
            seconds
        );
    } else {
        crate::println!("[gflux-r0] boot RTC unavailable; realtime starts at epoch");
    }
    crate::sidecar::enable_linux_timers(info.tsc_hz);
    let pointer = unsafe { core::ptr::addr_of_mut!(BOOT_PAGE.0).cast::<LinuxBootInfo>() };
    unsafe {
        for cpu_id in 0..cpu_count {
            pointer
                .add(cpu_id as usize)
                .write(LinuxBootInfo { cpu_id, ..info });
        }
        mapper.map_page_to(
            pointer as u64,
            gflux_r0::layout::probe_physical(pointer as u64),
            PRESENT | USER | NX,
        );
    }
    NEXT_TABLE.store(mapper.next_table, Ordering::Release);
    crate::smp::synchronize_loader_mappings();
    pointer as u64
}

pub fn r0_root() -> u64 {
    kernel_physical(core::ptr::addr_of!(pml4_table) as u64)
}

pub fn kernel_root() -> u64 {
    if crate::instance::active() {
        return crate::instance::kernel_root();
    }
    let native = NATIVE_ROOT.load(Ordering::Acquire);
    if native != 0 {
        native
    } else {
        kernel_physical(core::ptr::addr_of!(pml4_table) as u64)
    }
}

pub fn pt_frame(frame: u64) -> bool {
    if crate::instance::active() {
        return crate::instance::pt_frame(frame);
    }
    let start = PT_START.load(Ordering::Acquire);
    start != 0
        && frame.is_multiple_of(PAGE_SIZE)
        && frame >= start
        && frame - start < PT_SIZE.load(Ordering::Relaxed)
}

pub fn adopt_kernel_root(root: u64) -> bool {
    if crate::instance::active() {
        return crate::instance::adopt_root(root);
    }
    root == PT_START.load(Ordering::Acquire)
        && root != 0
        && NATIVE_ROOT
            .compare_exchange(0, root, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
}

/// The image and allocated memory pool use the biased R3 direct map. Validate
/// every leaf, not merely the arena bounds, before r0 touches a CPL3 buffer.
pub fn user_range(address: u64, length: u64, writable: bool, executable: bool) -> bool {
    let Some(end) = address.checked_add(length) else {
        return false;
    };
    if length == 0
        || !(shared_span(address, end) || (address >= VMALLOC_START && end <= VMALLOC_END))
    {
        return false;
    }
    let mut page = address & !(PAGE_SIZE - 1);
    while page < end {
        let Some(leaf) = user_leaf(page) else {
            return false;
        };
        if leaf & (PRESENT | USER) != PRESENT | USER
            || (writable && leaf & WRITABLE == 0)
            || (executable && leaf & NX != 0)
        {
            return false;
        }
        page += PAGE_SIZE;
    }
    true
}

fn user_leaf(address: u64) -> Option<u64> {
    user_translation(address).map(|(flags, _)| flags)
}

pub(crate) fn user_translation(address: u64) -> Option<(u64, u64)> {
    translate_root(kernel_root(), address)
}

pub(crate) fn translate_root(mut table: u64, address: u64) -> Option<(u64, u64)> {
    let mut writable = true;
    let mut nx = false;
    for shift in [39, 30, 21, 12] {
        let entry = unsafe {
            read_volatile(physical_pointer::<u64>(table).add(((address >> shift) & 511) as usize))
        };
        if entry & (PRESENT | USER) != PRESENT | USER {
            return None;
        }
        writable &= entry & WRITABLE != 0;
        nx |= entry & NX != 0;
        if shift == 12 || (shift != 39 && entry & HUGE != 0) {
            let offset_mask = (1_u64 << shift) - 1;
            return Some((
                (entry & !(WRITABLE | NX))
                    | if writable { WRITABLE } else { 0 }
                    | if nx { NX } else { 0 },
                (entry & ADDRESS_MASK & !offset_mask) | (address & offset_mask),
            ));
        }
        table = entry & ADDRESS_MASK;
    }
    None
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn kernel_buffer_range(address: u64, length: usize) -> bool {
    address.checked_add(length as u64).is_some_and(|end| {
        shared_span(address, end) || (address >= VMALLOC_START && end <= VMALLOC_END)
    })
}

fn shared_span(address: u64, end: u64) -> bool {
    if crate::instance::active() {
        return crate::instance::shared_span(address, end);
    }
    let start = POOL_START.load(Ordering::Acquire);
    let pool_end = POOL_END.load(Ordering::Acquire);
    (start == LINUX_RAM_START && address >= LINUX_SHARED_START && end <= R3_DIRECT_BASE + pool_end)
        || (address >= LINUX_SHARED_START && end <= R3_DIRECT_BASE + LINUX_IMAGE_END)
        || (address >= R3_DIRECT_BASE + start && end <= R3_DIRECT_BASE + pool_end)
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn physical_shared_range(address: u64, end: u64) -> bool {
    if crate::instance::active() {
        return crate::instance::physical_span(address, end);
    }
    (address >= LINUX_IMAGE_START && end <= LINUX_IMAGE_END)
        || (address >= POOL_START.load(Ordering::Acquire)
            && end <= POOL_END.load(Ordering::Acquire))
}

/// Copy an authenticated Flux-domain buffer. R3 and R0 are the same TCB.
///
/// # Safety
/// The caller must authenticate the Flux domain (or use a previously registered
/// kernel-owned object). R3 must keep the whole buffer mapped, readable and
/// stable until the operation finishes; App pointers require R3 uaccess first.
/// The destination must not overlap the source. Diagnostic builds retain the
/// software walk; it is not a substitute for this lifetime contract.
pub unsafe fn copy_from_kernel_buffer(address: u64, output: &mut [u8]) -> bool {
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    {
        checked_copy_from_kernel_buffer(address, output)
    }
    #[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
    {
        unsafe { copy_kernel_bytes(address as *const u8, output.as_mut_ptr(), output.len()) };
        true
    }
}

/// Publish to a Flux-domain buffer under the same ownership contract as read.
///
/// # Safety
/// The authenticated/registered destination must be writable, nonoverlapping
/// with input and kept mapped/exclusively owned through this operation.
pub unsafe fn copy_to_kernel_buffer(address: u64, input: &[u8]) -> bool {
    #[cfg(any(debug_assertions, feature = "trusted-checks"))]
    {
        checked_copy_to_kernel_buffer(address, input)
    }
    #[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
    {
        unsafe { copy_kernel_bytes(input.as_ptr(), address as *mut u8, input.len()) };
        true
    }
}

#[cfg(not(any(debug_assertions, feature = "trusted-checks")))]
unsafe fn copy_kernel_bytes(source: *const u8, destination: *mut u8, length: usize) {
    // Preserve explicit loads/stores of cross-domain memory. No software
    // translation is needed: kernel mappings are shared by all native roots.
    if (source as usize | destination as usize | length).is_multiple_of(8) {
        for index in 0..length / 8 {
            unsafe {
                write_volatile(
                    destination.cast::<u64>().add(index),
                    read_volatile(source.cast::<u64>().add(index)),
                )
            };
        }
    } else {
        for index in 0..length {
            unsafe { write_volatile(destination.add(index), read_volatile(source.add(index))) };
        }
    }
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn checked_copy_from_kernel_buffer(address: u64, output: &mut [u8]) -> bool {
    if !kernel_buffer_range(address, output.len()) {
        return false;
    }
    let mut done = 0;
    while done < output.len() {
        let current = address + done as u64;
        let Some((_, physical)) = user_translation(current) else {
            return false;
        };
        let count = (output.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if !physical
            .checked_add(count as u64)
            .is_some_and(|end| physical_shared_range(physical, end))
        {
            return false;
        }
        if physical.is_multiple_of(8) && count.is_multiple_of(8) {
            for index in 0..count / 8 {
                let word = unsafe { read_volatile(physical_pointer::<u64>(physical).add(index)) };
                output[done + index * 8..done + index * 8 + 8].copy_from_slice(&word.to_ne_bytes());
            }
        } else {
            for index in 0..count {
                output[done + index] =
                    unsafe { read_volatile(physical_pointer::<u8>(physical + index as u64)) };
            }
        }
        done += count;
    }
    true
}

#[cfg(any(debug_assertions, feature = "trusted-checks"))]
fn checked_copy_to_kernel_buffer(address: u64, input: &[u8]) -> bool {
    if !kernel_buffer_range(address, input.len()) {
        return false;
    }
    let mut done = 0;
    while done < input.len() {
        let current = address + done as u64;
        let Some((flags, physical)) = user_translation(current) else {
            return false;
        };
        let count = (input.len() - done).min((PAGE_SIZE - (current & (PAGE_SIZE - 1))) as usize);
        if flags & WRITABLE == 0
            || !physical
                .checked_add(count as u64)
                .is_some_and(|end| physical_shared_range(physical, end))
        {
            return false;
        }
        // R0's task-owned exception context is a long aligned snapshot.
        // Keep volatile stores to the checked physical backing, but publish
        // aligned runs a word at a time instead of one byte at a time.
        if physical.is_multiple_of(8) && count.is_multiple_of(8) {
            let source = unsafe { input.as_ptr().add(done) };
            let destination = physical_pointer::<u64>(physical);
            for index in 0..count / 8 {
                let word = unsafe { read_unaligned(source.add(index * 8).cast::<u64>()) };
                unsafe { write_volatile(destination.add(index), word) };
            }
        } else {
            for index in 0..count {
                unsafe {
                    write_volatile(
                        physical_pointer::<u8>(physical + index as u64),
                        input[done + index],
                    )
                };
            }
        }
        done += count;
    }
    true
}

// Convert cross-CPU permanent kernel registrations to supervisor aliases.
pub fn permanent_pointer(address: u64) -> Option<u64> {
    let (_, physical) = user_translation(address)?;
    Some(gflux_r0::layout::direct_address(physical))
}
pub fn requested_memory(info_address: u32) -> Option<u64> {
    let info =
        unsafe { read_unaligned(physical_pointer::<MultibootPrefix>(u64::from(info_address))) };
    requested_r3_memory(&info).expect("invalid instance memory size")
}
pub fn select_high_memory(info_address: u32, flags: u32, size: u64) -> Option<(u64, u64)> {
    select_high_ram(info_address, flags, size)
}
