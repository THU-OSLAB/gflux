//! Boot-time instance layout. R3 keeps its native PTE/MPK implementation.
//! Each instance has private ELF backing, RAM, hardware roots and CPU routes.
use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use gflux_r0::abi::LinuxBootInfo;
use gflux_r0::cpu_alloc::{R0CpuLease, r0cpu_mask};
use gflux_r0::elf::{ElfImage, LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};
use gflux_r0::layout::{R3_DIRECT_BASE, physical_pointer};
use gflux_r0::mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};

const PAGE: u64 = 4096;
const HUGE: u64 = 2 * 1024 * 1024;
// Loader staging is dead after all ELF segments have been installed. Reserve
// supervisor-only XSTATE pages below the private boot metadata, outside every
// R3 mapping, rather than growing the R0 linker/per-CPU image into probe RAM.
const XSTATE_OFFSET: u64 = 56 * 1024 * 1024;
const INFO_OFFSET: u64 = 60 * 1024 * 1024;
const STACK_OFFSET: u64 = 62 * 1024 * 1024;
const STACK_SIZE: u64 = 16 * 1024;
const ADDRESS: u64 = 0x000f_ffff_ffff_f000;
const P: u64 = 1;
const W: u64 = 2;
const U: u64 = 4;
const H: u64 = 128;
const NX: u64 = 1 << 63;
const COUNT: usize = 2;

struct Instance {
    bias: AtomicU64,
    size: AtomicU64,
    source_size: AtomicU64,
    entry: AtomicU64,
    r0cpu_mask: AtomicU64,
    pt_start: AtomicU64,
    pt_size: AtomicU64,
    root: AtomicU64,
    adopted: AtomicBool,
}
impl Instance {
    const fn new() -> Self {
        Self {
            bias: AtomicU64::new(0),
            size: AtomicU64::new(0),
            source_size: AtomicU64::new(0),
            entry: AtomicU64::new(0),
            r0cpu_mask: AtomicU64::new(0),
            pt_start: AtomicU64::new(0),
            pt_size: AtomicU64::new(0),
            root: AtomicU64::new(0),
            adopted: AtomicBool::new(false),
        }
    }
}
static INSTANCES: [Instance; COUNT] = [const { Instance::new() }; COUNT];
static ACTIVE: AtomicBool = AtomicBool::new(false);
static STAGED: AtomicBool = AtomicBool::new(false);
static LOCAL_ELASTIC: AtomicBool = AtomicBool::new(false);
static PCI_OWNERS: [AtomicU64; 256] = [const { AtomicU64::new(0) }; 256];

pub fn active() -> bool {
    ACTIVE.load(Ordering::Acquire)
}
pub fn elastic_enabled() -> bool {
    active() && LOCAL_ELASTIC.load(Ordering::Acquire)
}

pub(crate) fn xstate_buffer(cpu: usize, slot: usize) -> *mut u8 {
    assert!(active() && cpu < crate::MAX_CPUS && slot < COUNT);
    let physical = INSTANCES[0].bias.load(Ordering::Acquire)
        + XSTATE_OFFSET
        + (cpu * COUNT + slot) as u64 * PAGE;
    physical_pointer(physical)
}

pub fn current_owner() -> u64 {
    crate::smp::syscall_state().owner()
}
fn instance(owner: u64) -> Option<&'static Instance> {
    usize::try_from(owner.checked_sub(1)?)
        .ok()
        .and_then(|i| INSTANCES.get(i))
}
pub fn current_index() -> usize {
    if active() {
        current_owner().saturating_sub(1) as usize
    } else {
        0
    }
}
pub fn root_for(owner: u64) -> Option<u64> {
    instance(owner)
        .map(|i| i.root.load(Ordering::Acquire))
        .filter(|r| *r != 0)
}
pub fn kernel_root() -> u64 {
    root_for(current_owner()).unwrap_or_else(crate::image::r0_root)
}
pub fn pt_frame(frame: u64) -> bool {
    instance(current_owner()).is_some_and(|i| {
        let start = i.pt_start.load(Ordering::Acquire);
        frame.is_multiple_of(PAGE)
            && frame >= start
            && frame - start < i.pt_size.load(Ordering::Acquire)
    })
}
pub fn adopt_root(root: u64) -> bool {
    instance(current_owner()).is_some_and(|i| {
        root == i.root.load(Ordering::Acquire)
            && i.adopted
                .compare_exchange(false, true, Ordering::AcqRel, Ordering::Acquire)
                .is_ok()
    })
}
pub fn shared_span(address: u64, end: u64) -> bool {
    instance(current_owner()).is_some_and(|i| {
        address >= R3_DIRECT_BASE + LINUX_IMAGE_START
            && end <= R3_DIRECT_BASE + i.size.load(Ordering::Acquire)
    })
}
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
pub fn physical_span(address: u64, end: u64) -> bool {
    instance(current_owner()).is_some_and(|i| {
        let bias = i.bias.load(Ordering::Acquire);
        address >= bias + LINUX_IMAGE_START && end <= bias + i.size.load(Ordering::Acquire)
    })
}
pub fn pci_allowed(bdf: u64) -> bool {
    !active()
        || (bdf < 256
            && current_owner() != 0
            && PCI_OWNERS[bdf as usize].load(Ordering::Acquire) == current_owner())
}
pub fn boot_stack(r0cpu: usize) -> u64 {
    let owner = crate::smp::owner_of(r0cpu);
    let logical = crate::smp::r3cpu_of(r0cpu);
    assert!(instance(owner).is_some());
    R3_DIRECT_BASE + STACK_OFFSET + (logical + 1) * STACK_SIZE
}

#[repr(C)]
struct Module {
    start: u32,
    end: u32,
    command: u32,
    reserved: u32,
}

fn command_line(address: u32) -> ([u8; 256], usize) {
    assert!(address < 1024 * 1024);
    let mut bytes = [0; 256];
    for (index, slot) in bytes.iter_mut().enumerate() {
        assert!(u64::from(address) + (index as u64) < 1024 * 1024);
        *slot = unsafe { read_volatile(physical_pointer::<u8>(u64::from(address) + index as u64)) };
        if *slot == 0 {
            return (bytes, index);
        }
    }
    panic!("unterminated module command line")
}

/// Stage both ELF files before bring-up probes reuse their low physical pages.
pub unsafe fn stage(info_address: u32) {
    assert!(info_address < 1024 * 1024 - 52);
    let info = u64::from(info_address);
    let flags = unsafe { read_unaligned(physical_pointer::<u32>(info)) };
    if flags & (1 << 3) == 0 {
        return;
    }
    let count = unsafe { read_unaligned(physical_pointer::<u32>(info + 20)) };
    if count <= 1 {
        return;
    }
    assert_eq!(
        count as usize, COUNT,
        "instance boot currently accepts two R3 modules"
    );
    let modules = unsafe { read_unaligned(physical_pointer::<u32>(info + 24)) };
    assert!(modules < 1024 * 1024 - (COUNT * size_of::<Module>()) as u32);
    let requested = crate::image::requested_memory(info_address).unwrap_or(512 * 1024 * 1024);
    let slot_size = LINUX_IMAGE_END + requested;
    let (base, _) = crate::image::select_high_memory(info_address, flags, slot_size * COUNT as u64)
        .expect("two R3 arenas require backed high RAM");
    let mut elastic_mode = None;
    for (index, item) in INSTANCES.iter().enumerate() {
        let module =
            unsafe { read_unaligned(physical_pointer::<Module>(u64::from(modules)).add(index)) };
        assert!(module.start >= 6 * 1024 * 1024 && module.end > module.start);
        let length = u64::from(module.end - module.start);
        assert!(length <= LINUX_IMAGE_START);
        let bias = base + index as u64 * slot_size;
        unsafe {
            copy_nonoverlapping(
                physical_pointer::<u8>(u64::from(module.start)),
                physical_pointer::<u8>(bias),
                length as usize,
            );
        }
        item.bias.store(bias, Ordering::Relaxed);
        item.size.store(slot_size, Ordering::Relaxed);
        item.source_size.store(length, Ordering::Relaxed);
        assert_ne!(
            module.command, 0,
            "instance needs explicit gflux.cpus placement"
        );
        {
            let (bytes, length) = command_line(module.command);
            let command =
                core::str::from_utf8(&bytes[..length]).expect("module command must be UTF-8");
            let mode = command
                .split_ascii_whitespace()
                .find_map(|x| x.strip_prefix("gflux.elastic="));
            let shared = match mode {
                None => false,
                Some("local") => true,
                _ => panic!("unknown instance elasticity mode"),
            };
            assert!(
                elastic_mode.is_none_or(|previous| previous == shared),
                "all instances must use the same elasticity mode"
            );
            elastic_mode = Some(shared);
            let mut placement = command
                .split_ascii_whitespace()
                .filter_map(|part| part.strip_prefix("gflux.cpus="));
            let cpus = placement
                .next()
                .expect("instance needs explicit gflux.cpus placement");
            assert!(placement.next().is_none(), "duplicate gflux.cpus placement");
            item.r0cpu_mask.store(
                r0cpu_mask(cpus).expect("invalid gflux.cpus list"),
                Ordering::Relaxed,
            );
            if let Some(devices) = command
                .split_ascii_whitespace()
                .find_map(|x| x.strip_prefix("gflux.pci="))
            {
                for value in devices.split(',').filter(|x| !x.is_empty()) {
                    let bdf = u8::from_str_radix(value.strip_prefix("0x").unwrap_or(value), 16)
                        .expect("gflux.pci uses hexadecimal bus-0 devfn values");
                    assert_eq!(
                        PCI_OWNERS[bdf as usize].swap(index as u64 + 1, Ordering::Relaxed),
                        0,
                        "PCI grant overlaps another instance"
                    );
                }
            }
        }
        crate::println!(
            "[gflux-r0] instance {} ELF staged: bias={:#x} arena_bytes={} module_bytes={}",
            index + 1,
            bias,
            slot_size,
            length
        );
    }
    LOCAL_ELASTIC.store(elastic_mode.unwrap_or(false), Ordering::Release);
    STAGED.store(true, Ordering::Release);
}

struct Mapper {
    root: u64,
    next: u64,
    end: u64,
}
impl Mapper {
    unsafe fn table(&mut self) -> u64 {
        let page = self.next;
        assert!(
            page + PAGE <= self.end,
            "instance PT bootstrap reserve exhausted"
        );
        self.next += PAGE;
        unsafe {
            write_bytes(physical_pointer::<u8>(page), 0, PAGE as usize);
        }
        page
    }
    unsafe fn map(&mut self, mut va: u64, mut pa: u64, end: u64, flags: u64) {
        while pa < end {
            let huge = va.is_multiple_of(HUGE) && pa.is_multiple_of(HUGE) && end - pa >= HUGE;
            let leaf_shift = if huge { 21 } else { 12 };
            let mut table = self.root;
            for shift in [39, 30, 21] {
                if shift == leaf_shift {
                    break;
                }
                let slot =
                    unsafe { physical_pointer::<u64>(table).add(((va >> shift) & 511) as usize) };
                let mut entry = unsafe { read_volatile(slot) };
                if entry & P == 0 {
                    let child = unsafe { self.table() };
                    entry = child | P | W | U;
                    unsafe {
                        write_volatile(slot, entry);
                    }
                }
                assert_eq!(entry & H, 0);
                table = entry & ADDRESS;
            }
            let slot =
                unsafe { physical_pointer::<u64>(table).add(((va >> leaf_shift) & 511) as usize) };
            assert_eq!(
                unsafe { read_volatile(slot) },
                0,
                "overlapping instance mapping"
            );
            unsafe {
                write_volatile(slot, pa | flags | if huge { H } else { 0 });
            }
            let step = 1 << leaf_shift;
            va += step;
            pa += step;
        }
    }
}

pub unsafe fn load(r0cpu_mask: u64) -> Option<u64> {
    if !STAGED.load(Ordering::Acquire) {
        return None;
    }
    let leases = core::array::from_fn::<_, COUNT, _>(|index| R0CpuLease {
        owner: index as u32 + 1,
        r0cpu_mask: INSTANCES[index].r0cpu_mask.load(Ordering::Relaxed),
    });
    crate::boot_cpus::install_instances(r0cpu_mask, leases, LOCAL_ELASTIC.load(Ordering::Acquire));
    crate::smp::install_instance_routes(r0cpu_mask, leases);
    for (index, (item, lease)) in INSTANCES.iter().zip(leases).enumerate() {
        item.r0cpu_mask.store(lease.r0cpu_mask, Ordering::Relaxed);
        let bias = item.bias.load(Ordering::Relaxed);
        let size = item.size.load(Ordering::Relaxed);
        let pool_start = bias + LINUX_IMAGE_END;
        let pool_size = size - LINUX_IMAGE_END;
        let pt_size = (pool_size / 16) & !(PAGE - 1);
        let pt_start = bias + size - pt_size;
        // Mapper::table initializes each actual bootstrap table. Ordinary
        // RAM and the unused PT reserve acquire backing only on first use.
        let mut mapper = Mapper {
            root: pt_start,
            next: pt_start,
            end: pt_start + pt_size,
        };
        assert_eq!(unsafe { mapper.table() }, pt_start);
        unsafe {
            copy_nonoverlapping(
                physical_pointer::<u64>(crate::image::r0_root()).add(256),
                physical_pointer::<u64>(pt_start).add(256),
                256,
            );
        }
        for slot in (VMALLOC_START >> PGD_SHIFT)..(VMALLOC_END >> PGD_SHIFT) {
            let child = unsafe { mapper.table() };
            unsafe {
                write_volatile(
                    physical_pointer::<u64>(pt_start).add(slot as usize),
                    child | P | W | U | 0x60,
                );
            }
        }
        let source = unsafe {
            core::slice::from_raw_parts(
                physical_pointer::<u8>(bias),
                item.source_size.load(Ordering::Relaxed) as usize,
            )
        };
        let image = ElfImage::parse(source, LINUX_IMAGE_START, LINUX_IMAGE_END)
            .expect("invalid instance ELF");
        for segment in image.segments() {
            let data = image.segment_bytes(&segment);
            let physical = bias + segment.physical_address;
            let footprint = (segment.memory_size + PAGE - 1) & !(PAGE - 1);
            unsafe {
                write_bytes(physical_pointer::<u8>(physical), 0, footprint as usize);
                copy_nonoverlapping(data.as_ptr(), physical_pointer::<u8>(physical), data.len());
                mapper.map(
                    R3_DIRECT_BASE + segment.physical_address,
                    physical,
                    physical + footprint,
                    P | U
                        | if segment.flags & PF_WRITE != 0 { W } else { 0 }
                        | if segment.flags & PF_EXECUTE == 0 {
                            NX
                        } else {
                            0
                        },
                );
            }
        }
        unsafe {
            mapper.map(
                R3_DIRECT_BASE + LINUX_IMAGE_END,
                pool_start,
                bias + size,
                P | W | U | NX,
            );
            mapper.map(
                R3_DIRECT_BASE + INFO_OFFSET,
                bias + INFO_OFFSET,
                bias + INFO_OFFSET + PAGE,
                P | U | NX,
            );
            mapper.map(
                R3_DIRECT_BASE + STACK_OFFSET,
                bias + STACK_OFFSET,
                bias + STACK_OFFSET + lease.r0cpu_mask.count_ones() as u64 * STACK_SIZE,
                P | W | U | NX,
            );
        }
        let mut info = LinuxBootInfo {
            cpu_count: lease.r0cpu_mask.count_ones(),
            memory_start: pool_start,
            memory_size: pool_size,
            tsc_hz: crate::cpu::tsc_hz(),
            pt_start,
            pt_size,
            pt_bootstrap_pages: (mapper.next - pt_start) / PAGE,
            physical_bias: bias,
            instance_id: index as u64 + 1,
            ..LinuxBootInfo::new()
        };
        if let Some((seconds, tsc)) = crate::rtc::boot_sample(info.tsc_hz) {
            info.rtc_seconds = seconds;
            info.rtc_tsc = tsc;
        }
        let output = physical_pointer::<LinuxBootInfo>(bias + INFO_OFFSET);
        for cpu_id in 0..info.cpu_count {
            unsafe {
                output
                    .add(cpu_id as usize)
                    .write(LinuxBootInfo { cpu_id, ..info });
            }
        }
        item.entry.store(image.entry(), Ordering::Relaxed);
        item.pt_start.store(pt_start, Ordering::Relaxed);
        item.pt_size.store(pt_size, Ordering::Relaxed);
        item.root.store(pt_start, Ordering::Release);
        crate::println!(
            "[gflux-r0] instance {} ready: r0cpu_mask={:#x} bias={:#x} root={:#x} RAM={:#x}+{:#x}",
            index + 1,
            lease.r0cpu_mask,
            bias,
            pt_start,
            pool_start,
            pool_size
        );
    }
    unsafe {
        write_bytes(
            physical_pointer::<u8>(INSTANCES[0].bias.load(Ordering::Relaxed) + XSTATE_OFFSET),
            0,
            crate::MAX_CPUS * COUNT * PAGE as usize,
        );
    }
    ACTIVE.store(true, Ordering::Release);
    crate::sidecar::enable_linux_timers(crate::cpu::tsc_hz());
    Some(INSTANCES[0].entry.load(Ordering::Acquire))
}

pub fn start_all() {
    let mut assigned = 0;
    for (index, item) in INSTANCES.iter().enumerate() {
        assigned |= item.r0cpu_mask.load(Ordering::Acquire);
        crate::smp::start_linux(
            index as u64 + 1,
            item.entry.load(Ordering::Acquire),
            R3_DIRECT_BASE + INFO_OFFSET,
            item.r0cpu_mask.load(Ordering::Acquire),
        );
    }
    crate::smp::park_unused(
        crate::smp::online_mask() & !assigned & !(1 << crate::lapic::LocalApic::current().id()),
    );
}
