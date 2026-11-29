//! Decode deployment input and stage Seeds before probe pages are reused.
use super::BootArena;
use crate::abi::instance::InstanceId;
use crate::boot::cpu_assignment::{CpuAssignment, r0cpu_mask};
use crate::instance::image::ImageSeed;
use crate::instance::memory::layout::*;
use crate::instance::{Instance, InstanceMemory};
use crate::mm::elf::{LINUX_IMAGE_END, LINUX_IMAGE_START};
use crate::mm::layout::physical_pointer;
use crate::sync::SpinLock;
use core::ptr::{read_unaligned, read_volatile};
pub(super) struct BootBuilder {
    pub(super) arena: BootArena,
    pub(super) instances: &'static [Instance],
    pub(super) shared: bool,
    pub(super) pci_owners: [u64; 256],
}
// Only the BSP takes this lock, across boot phases. Runtime reads never use it.
pub(super) static STAGED: SpinLock<Option<BootBuilder>> = SpinLock::new(None);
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
    let manifest = last.starts_with(crate::boot::manifest::MAGIC.as_bytes());
    let seeds = modules.len() - usize::from(manifest);
    let text = if manifest {
        Some(core::str::from_utf8(last).expect("manifest UTF-8"))
    } else {
        None
    };
    let count = if let Some(text) = text {
        crate::boot::manifest::specs(text, seeds)
            .expect("invalid instance manifest")
            .count()
    } else {
        seeds
    };
    let requested = super::requested_memory(info).unwrap_or(512 * 1024 * 1024);
    let size = LINUX_IMAGE_END + requested;
    let stride = (size + SECTION - 1) & !(SECTION - 1);
    // Virtual budget is calculated from actual registry/seed counts. Only
    // allocations and copied segments touch backing; unused image holes do not.
    let metadata = (count as u64)
        .checked_mul(
            (size_of::<Instance>()
                + size_of::<crate::io::console::Output>()
                + size_of::<CpuAssignment>()
                + crate::MAX_CPUS
                    * (8192
                        + size_of::<crate::instance::cpu::InstanceCpu>()
                        + 2 * size_of::<usize>())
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
    let (base, end) = super::select_high_memory(info, flags, total)
        .expect("deployment exceeds VM backed GPA capacity");
    let private_start =
        ((base + pool_bytes + LINUX_IMAGE_END + SECTION - 1) & !(SECTION - 1)) - LINUX_IMAGE_END;
    let mut pool = unsafe { BootArena::new(base, base + pool_bytes) };
    let mut pci_owners = [0_u64; 256];
    let index_pa = pool.alloc(
        core::alloc::Layout::array::<&ImageSeed>(seeds).unwrap(),
        false,
    );
    let seed_index = physical_pointer::<&ImageSeed>(index_pa);
    for (index, &module) in modules[..seeds].iter().enumerate() {
        let bytes = module_bytes(module);
        let duplicate = (0..index).find(|&earlier| module_bytes(modules[earlier]) == bytes);
        let seed = if let Some(earlier) = duplicate {
            unsafe { *seed_index.add(earlier) }
        } else {
            crate::boot::profile::mark("seed.build.begin");
            let value = ImageSeed::build(&mut pool, bytes);
            let seed = pool.value(value);
            crate::boot::profile::mark("seed.build.end");
            seed
        };
        unsafe { seed_index.add(index).write(seed) };
    }
    let mut specs = text.map(|t| crate::boot::manifest::specs(t, seeds).unwrap());
    let mut mode = None;
    let outputs = pool.array(count, |_| crate::io::console::Output::new());
    let items = pool.array(count, |index| {
        let (spec_seed, cpus, shared) = if let Some(specs) = &mut specs {
            let spec = specs.next().unwrap();
            for (word, mut devices) in spec.pci.into_iter().enumerate() {
                while devices != 0 {
                    let bit = devices.trailing_zeros() as usize;
                    devices &= devices - 1;
                    assert_eq!(
                        core::mem::replace(&mut pci_owners[word * 64 + bit], index as u64 + 1),
                        0,
                        "overlapping PCI grant"
                    );
                }
            }
            (
                spec.seed,
                spec.cpu_allocation(index).r0cpu_mask,
                spec.shared,
            )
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
                        core::mem::replace(&mut pci_owners[bdf as usize], index as u64 + 1),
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
        let seed = unsafe { *seed_index.add(spec_seed) };
        Instance::new(
            InstanceId::from_index(index),
            InstanceMemory::shared(private_start + index as u64 * stride, size, seed),
            cpus,
            &outputs[index],
        )
    });
    let builder = BootBuilder {
        arena: pool,
        instances: items,
        shared: mode.unwrap(),
        pci_owners,
    };
    assert!(
        STAGED.lock().replace(builder).is_none(),
        "boot plan already staged"
    );
    assert!(private_start + count as u64 * stride <= end);
    crate::println!(
        "[gflux-monitor] seed registry ready: seeds={} instances={} pool={:#x}+{:#x}",
        seeds,
        count,
        base,
        pool_bytes
    );
}
