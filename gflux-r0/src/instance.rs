//! Dynamic boot registry and per-image seeds. Instances own mutable state;
//! a seed retains one immutable loaded template independently of any instance.
use crate::{
    boot_pool::BootPool,
    seed::{CACHE_VA, ImageSeed, SharedSegment},
};
use core::ptr::{copy_nonoverlapping, read_unaligned, read_volatile, write_bytes, write_volatile};
use core::sync::atomic::{AtomicBool, AtomicPtr, AtomicU8, AtomicU64, AtomicUsize, Ordering};
use gflux_r0::abi::LinuxBootInfo;
use gflux_r0::cpu_alloc::{R0CpuLease, r0cpu_mask};
use gflux_r0::elf::{LINUX_IMAGE_END, LINUX_IMAGE_START, PF_EXECUTE, PF_WRITE};
use gflux_r0::layout::{R3_DIRECT_BASE, physical_pointer};
use gflux_r0::mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};
const PAGE: u64 = 4096;
const HUGE: u64 = 2 * 1024 * 1024;
// Linux SPARSEMEM allocates struct-page metadata per 256-MiB section.
// Align RAM, rather than charging a small instance for two sections.
const SECTION: u64 = 256 * 1024 * 1024;
const INFO_OFFSET: u64 = 60 * 1024 * 1024;
const STACK_OFFSET: u64 = 62 * 1024 * 1024;
const STACK_SIZE: u64 = 16 * 1024;
const ADDRESS: u64 = 0x000f_ffff_ffff_f000;
const P: u64 = 1;
const W: u64 = 2;
const U: u64 = 4;
const H: u64 = 128;
const NX: u64 = 1 << 63;

pub(crate) struct Instance {
    bias: u64,
    size: u64,
    seed: &'static ImageSeed,
    entry: AtomicU64,
    r0cpu_mask: AtomicU64,
    pt_start: AtomicU64,
    pt_size: AtomicU64,
    root: AtomicU64,
    adopted: AtomicBool,
    mpk: AtomicU8,
    console: crate::console::Output,
    residents: [AtomicPtr<crate::residency::Resident>; crate::MAX_CPUS],
}
impl Instance {
    fn new(bias: u64, size: u64, seed: &'static ImageSeed, cpus: u64) -> Self {
        Self {
            bias,
            size,
            seed,
            entry: AtomicU64::new(0),
            r0cpu_mask: AtomicU64::new(cpus),
            pt_start: AtomicU64::new(0),
            pt_size: AtomicU64::new(0),
            root: AtomicU64::new(0),
            adopted: AtomicBool::new(false),
            mpk: AtomicU8::new(0),
            console: crate::console::Output::new(),
            residents: [const { AtomicPtr::new(core::ptr::null_mut()) }; crate::MAX_CPUS],
        }
    }
    pub(crate) fn cpu_mask(&self) -> u64 {
        self.r0cpu_mask.load(Ordering::Acquire)
    }
    pub(crate) fn publish_resident(
        &self,
        cpu: usize,
        resident: &'static crate::residency::Resident,
    ) {
        self.residents[cpu].store(core::ptr::from_ref(resident).cast_mut(), Ordering::Release);
    }
    pub(crate) fn resident(&self, cpu: usize) -> Option<&'static crate::residency::Resident> {
        unsafe { self.residents.get(cpu)?.load(Ordering::Acquire).as_ref() }
    }
}
static INSTANCES: AtomicPtr<Instance> = AtomicPtr::new(core::ptr::null_mut());
static INSTANCE_COUNT: AtomicUsize = AtomicUsize::new(0);
static ACTIVE: AtomicBool = AtomicBool::new(false);
static SHARED: AtomicBool = AtomicBool::new(false);
static POOL_NEXT: AtomicU64 = AtomicU64::new(0);
static POOL_END: AtomicU64 = AtomicU64::new(0);
static PCI_OWNERS: [AtomicU64; 256] = [const { AtomicU64::new(0) }; 256];
pub fn active() -> bool {
    ACTIVE.load(Ordering::Acquire)
}
pub fn elastic_enabled() -> bool {
    active() && SHARED.load(Ordering::Acquire)
}
pub(crate) fn all() -> &'static [Instance] {
    let n = INSTANCE_COUNT.load(Ordering::Acquire);
    if n == 0 {
        return &[];
    }
    unsafe { core::slice::from_raw_parts(INSTANCES.load(Ordering::Relaxed), n) }
}
fn instance(owner: u64) -> Option<&'static Instance> {
    all().get(usize::try_from(owner.checked_sub(1)?).ok()?)
}
pub(crate) fn resident(owner: u64, cpu: usize) -> Option<&'static crate::residency::Resident> {
    instance(owner)?.resident(cpu)
}
pub(crate) fn console(owner: u64) -> Option<&'static crate::console::Output> {
    instance(owner).map(|i| &i.console)
}
pub(crate) fn mpk_mode(owner: u64) -> Option<&'static AtomicU8> {
    instance(owner).map(|i| &i.mpk)
}
pub fn current_owner() -> u64 {
    crate::smp::syscall_state().owner()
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
        (address >= R3_DIRECT_BASE + LINUX_IMAGE_START && end <= R3_DIRECT_BASE + i.size)
            || (address >= CACHE_VA && end <= CACHE_VA + PAGE)
    })
}
#[cfg(any(debug_assertions, feature = "trusted-checks"))]
pub fn physical_span(address: u64, end: u64) -> bool {
    instance(current_owner()).is_some_and(|i| {
        (address >= i.bias + LINUX_IMAGE_START && end <= i.bias + i.size)
            || i.seed.contains(address, end)
    })
}
pub fn pci_allowed(bdf: u64) -> bool {
    !active()
        || (bdf < 256
            && current_owner() != 0
            && PCI_OWNERS[bdf as usize].load(Ordering::Acquire) == current_owner())
}
pub fn boot_stack(cpu: usize) -> u64 {
    let owner = crate::smp::owner_of(cpu);
    assert!(instance(owner).is_some());
    R3_DIRECT_BASE + STACK_OFFSET + (crate::smp::r3cpu_of(cpu) + 1) * STACK_SIZE
}
#[repr(C)]
#[derive(Clone, Copy)]
struct Module {
    start: u32,
    end: u32,
    command: u32,
    reserved: u32,
}
fn command_line(address: u32) -> ([u8; 256], usize) {
    assert!(address < 1024 * 1024);
    let mut b = [0; 256];
    for (i, v) in b.iter_mut().enumerate() {
        assert!(u64::from(address) + (i as u64) < 1024 * 1024);
        *v = unsafe { read_volatile(physical_pointer::<u8>(u64::from(address) + i as u64)) };
        if *v == 0 {
            return (b, i);
        }
    }
    panic!("unterminated module command")
}
fn module_bytes(m: Module) -> &'static [u8] {
    assert!(
        m.start >= 1024 * 1024 && m.end > m.start,
        "invalid module range {:#x}..{:#x}",
        m.start,
        m.end
    );
    unsafe {
        core::slice::from_raw_parts(
            physical_pointer::<u8>(u64::from(m.start)),
            (m.end - m.start) as usize,
        )
    }
}
/// Build every Seed before boot probes may reuse low module pages. Manifest
/// records refer to Seed modules; many instances can refer to a single ELF.
pub unsafe fn stage(info: u32) {
    assert!(info < 1024 * 1024 - 52);
    let h = u64::from(info);
    let flags = unsafe { read_unaligned(physical_pointer::<u32>(h)) };
    if flags & (1 << 3) == 0 {
        return;
    }
    let modules = unsafe { read_unaligned(physical_pointer::<u32>(h + 20)) } as usize;
    if modules <= 1 {
        return;
    }
    let pa = unsafe { read_unaligned(physical_pointer::<u32>(h + 24)) };
    let table_bytes = modules
        .checked_mul(size_of::<Module>())
        .expect("module table overflow");
    assert!(table_bytes < 1024 * 1024 && (pa as usize) < 1024 * 1024 - table_bytes);
    let modules =
        unsafe { core::slice::from_raw_parts(physical_pointer::<Module>(u64::from(pa)), modules) };
    let last = module_bytes(*modules.last().unwrap());
    let manifest = last.starts_with(gflux_r0::boot_manifest::MAGIC.as_bytes());
    let seeds = modules.len() - usize::from(manifest);
    let text = if manifest {
        Some(core::str::from_utf8(last).expect("manifest UTF-8"))
    } else {
        None
    };
    let count = if let Some(text) = text {
        gflux_r0::boot_manifest::specs(text, seeds)
            .expect("invalid instance manifest")
            .count()
    } else {
        seeds
    };
    let requested = crate::image::requested_memory(info).unwrap_or(512 * 1024 * 1024);
    let size = LINUX_IMAGE_END + requested;
    let stride = (size + SECTION - 1) & !(SECTION - 1);
    // Virtual budget is calculated from actual registry/seed counts. Only
    // allocations and copied segments touch backing; unused image holes do not.
    let metadata = (count as u64)
        .checked_mul(
            (size_of::<Instance>()
                + size_of::<R0CpuLease>()
                + crate::MAX_CPUS
                    * (8192 + size_of::<crate::residency::Resident>() + 2 * size_of::<usize>())
                + 4096) as u64,
        )
        .expect("registry size overflow");
    let seed_budget = (seeds as u64)
        .checked_mul(LINUX_IMAGE_END - LINUX_IMAGE_START + HUGE + 16 * 1024)
        .expect("seed budget overflow");
    let pool_bytes = (metadata + seed_budget + 4 * 1024 * 1024 + HUGE - 1) & !(HUGE - 1);
    let total = pool_bytes
        .checked_add(SECTION)
        .expect("boot alignment budget overflow")
        .checked_add(
            stride
                .checked_mul(count as u64)
                .expect("instance capacity overflow"),
        )
        .expect("boot budget overflow");
    let (base, end) = crate::image::select_high_memory(info, flags, total)
        .expect("deployment exceeds VM backed GPA capacity");
    let private_start =
        ((base + pool_bytes + LINUX_IMAGE_END + SECTION - 1) & !(SECTION - 1)) - LINUX_IMAGE_END;
    let mut pool = BootPool::new(base, base + pool_bytes);
    let templates = pool.array(
        seeds,
        |_| AtomicPtr::<ImageSeed>::new(core::ptr::null_mut()),
    );
    for (index, &module) in modules[..seeds].iter().enumerate() {
        let bytes = module_bytes(module);
        let duplicate = (0..index).find(|&earlier| module_bytes(modules[earlier]) == bytes);
        let seed = if let Some(earlier) = duplicate {
            templates[earlier].load(Ordering::Relaxed)
        } else {
            crate::boot_profile::mark("seed.build.begin");
            let value = ImageSeed::build(&mut pool, bytes);
            let seed = pool.value(value);
            crate::boot_profile::mark("seed.build.end");
            seed as *mut ImageSeed
        };
        templates[index].store(seed, Ordering::Relaxed);
    }
    let mut specs = text.map(|t| gflux_r0::boot_manifest::specs(t, seeds).unwrap());
    let mut mode = None;
    let items = pool.array(count, |index| {
        let (spec_seed, cpus, shared) = if let Some(specs) = &mut specs {
            let spec = specs.next().unwrap();
            for (word, mut devices) in spec.pci.into_iter().enumerate() {
                while devices != 0 {
                    let bit = devices.trailing_zeros() as usize;
                    devices &= devices - 1;
                    assert_eq!(
                        PCI_OWNERS[word * 64 + bit].swap(index as u64 + 1, Ordering::Relaxed),
                        0,
                        "overlapping PCI grant"
                    );
                }
            }
            (spec.seed, spec.cpus, spec.shared)
        } else {
            let (b, n) = command_line(modules[index].command);
            let cmd = core::str::from_utf8(&b[..n]).expect("module command UTF-8");
            let cpus = cmd
                .split_ascii_whitespace()
                .find_map(|v| v.strip_prefix("gflux.cpus="))
                .expect("instance CPU placement required");
            let shared = cmd
                .split_ascii_whitespace()
                .find_map(|v| v.strip_prefix("gflux.elastic="))
                == Some("local");
            if let Some(devices) = cmd
                .split_ascii_whitespace()
                .find_map(|v| v.strip_prefix("gflux.pci="))
            {
                for value in devices.split(',').filter(|v| !v.is_empty()) {
                    let bdf = u8::from_str_radix(value.strip_prefix("0x").unwrap_or(value), 16)
                        .expect("PCI grant");
                    assert_eq!(
                        PCI_OWNERS[bdf as usize].swap(index as u64 + 1, Ordering::Relaxed),
                        0,
                        "overlapping PCI grant"
                    );
                }
            }
            (index, r0cpu_mask(cpus).expect("CPU placement"), shared)
        };
        assert!(
            mode.is_none_or(|old| old == shared),
            "mixed deployment modes"
        );
        mode = Some(shared);
        let seed = unsafe { &*templates[spec_seed].load(Ordering::Relaxed) };
        Instance::new(private_start + index as u64 * stride, size, seed, cpus)
    });
    INSTANCES.store(items.as_mut_ptr(), Ordering::Relaxed);
    INSTANCE_COUNT.store(count, Ordering::Release);
    SHARED.store(mode.unwrap(), Ordering::Release);
    POOL_NEXT.store(pool.next(), Ordering::Relaxed);
    POOL_END.store(base + pool_bytes, Ordering::Relaxed);
    assert!(private_start + count as u64 * stride <= end);
    crate::println!(
        "[gflux-r0] seed registry ready: seeds={} instances={} pool={:#x}+{:#x}",
        seeds,
        count,
        base,
        pool_bytes
    );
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
    if all().is_empty() {
        return None;
    }
    let mut pool = BootPool::new(
        POOL_NEXT.load(Ordering::Relaxed),
        POOL_END.load(Ordering::Relaxed),
    );
    let leases = pool.array(all().len(), |index| R0CpuLease {
        owner: index as u32 + 1,
        r0cpu_mask: all()[index].cpu_mask(),
    });
    crate::boot_cpus::install_instances(r0cpu_mask, leases, SHARED.load(Ordering::Acquire));
    crate::residency::install(&mut pool);
    crate::smp::install_instance_routes(r0cpu_mask, leases);
    for (index, item) in all().iter().enumerate() {
        let lease = leases[index];
        let bias = item.bias;
        let size = item.size;
        let pool_start = bias + LINUX_IMAGE_END;
        let pool_size = size - LINUX_IMAGE_END;
        let pt_size = (pool_size / 16) & !(PAGE - 1);
        let pt_start = bias + size - pt_size;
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
        let table_offset = (crate::MAX_CPUS * size_of::<LinuxBootInfo>()) as u64;
        let shared = physical_pointer::<SharedSegment>(bias + INFO_OFFSET + table_offset);
        // Include the shared kernel control page in both address conversions.
        unsafe {
            shared.write(SharedSegment {
                offset: CACHE_VA - R3_DIRECT_BASE,
                bytes: PAGE,
                physical: item.seed.state,
            })
        };
        let mut shared_count = 1;
        for segment in item.seed.segments[..item.seed.segment_count]
            .iter()
            .flatten()
        {
            let bytes = (segment.memory_size + PAGE - 1) & !(PAGE - 1);
            let readonly = segment.flags & PF_WRITE == 0;
            let physical = if readonly {
                let info = item.seed.shared(segment);
                unsafe { shared.add(shared_count).write(info) };
                shared_count += 1;
                item.seed.physical(segment)
            } else {
                let target = bias + segment.physical_address;
                unsafe {
                    copy_nonoverlapping(
                        physical_pointer::<u8>(item.seed.physical(segment)),
                        physical_pointer::<u8>(target),
                        bytes as usize,
                    );
                }
                target
            };
            unsafe {
                mapper.map(
                    R3_DIRECT_BASE + segment.physical_address,
                    physical,
                    physical + bytes,
                    P | U
                        | if readonly { 0 } else { W }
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
                CACHE_VA,
                item.seed.state,
                item.seed.state + PAGE,
                P | W | U | NX,
            );
            mapper.map(
                R3_DIRECT_BASE + STACK_OFFSET,
                bias + STACK_OFFSET,
                bias + STACK_OFFSET + lease.r0cpu_mask.count_ones() as u64 * STACK_SIZE,
                P | W | U | NX,
            );
        }
        assert!(table_offset + shared_count as u64 * size_of::<SharedSegment>() as u64 <= PAGE);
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
            shared_segments: R3_DIRECT_BASE + INFO_OFFSET + table_offset,
            shared_count: shared_count as u64,
            seed_state: CACHE_VA,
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
        item.entry.store(item.seed.entry, Ordering::Relaxed);
        item.pt_start.store(pt_start, Ordering::Relaxed);
        item.pt_size.store(pt_size, Ordering::Relaxed);
        item.root.store(pt_start, Ordering::Release);
        crate::println!(
            "[gflux-r0] instance {} ready: r0cpu_mask={:#x} seed_ro_bytes={} bias={:#x} root={:#x} RAM={:#x}+{:#x}",
            index + 1,
            lease.r0cpu_mask,
            item.seed.readonly_bytes,
            bias,
            pt_start,
            pool_start,
            pool_size
        );
    }
    ACTIVE.store(true, Ordering::Release);
    crate::sidecar::enable_linux_timers(crate::cpu::tsc_hz());
    Some(all()[0].entry.load(Ordering::Acquire))
}
pub fn start_all() {
    crate::boot_profile::mark("instances.ready");
    crate::boot_profile::dump();
    let mut assigned = 0;
    for (index, item) in all().iter().enumerate() {
        assigned |= item.cpu_mask();
        crate::smp::start_linux(
            index as u64 + 1,
            item.entry.load(Ordering::Acquire),
            R3_DIRECT_BASE + INFO_OFFSET,
            item.cpu_mask(),
        );
    }
    crate::smp::park_unused(
        crate::smp::online_mask() & !assigned & !(1 << crate::lapic::LocalApic::current().id()),
    );
}
