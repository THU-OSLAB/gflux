//! Construct private Linux mappings and publish the completed deployment.
use super::plan::{BootBuilder, STAGED};
use crate::abi::LinuxBootInfo;
use crate::boot::cpu_assignment::CpuAssignment;
use crate::instance::Runtime;
use crate::instance::image::{CACHE_VA, SharedSegment};
use crate::instance::memory::layout::*;
use crate::mm::elf::{LINUX_IMAGE_END, PF_EXECUTE, PF_WRITE};
use crate::mm::layout::{R3_DIRECT_BASE, physical_pointer};
use crate::mm::paging::{
    ADDRESS_MASK as ADDRESS, HUGE as H, NO_EXECUTE as NX, PRESENT as P, USER as U, WRITABLE as W,
};
use crate::mm::{PGD_SHIFT, VMALLOC_END, VMALLOC_START};
use core::ptr::{copy_nonoverlapping, read_volatile, write_bytes, write_volatile};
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
            let huge = flags & crate::instance::image::pages::COW == 0
                && va.is_multiple_of(HUGE)
                && pa.is_multiple_of(HUGE)
                && end - pa >= HUGE;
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
    let BootBuilder {
        mut arena,
        instances,
        shared: shared_mode,
        pci_owners,
    } = STAGED.lock().take()?;
    let assignments = arena.array(instances.len(), |index| CpuAssignment {
        owner: index as u32 + 1,
        r0cpu_mask: instances[index].cpu_mask(),
    });
    crate::boot::cpus::install_instances(r0cpu_mask, assignments, shared_mode);
    crate::sched::install(&mut arena, instances);
    crate::cpu::smp::install_instance_routes(r0cpu_mask, assignments, instances);
    for (index, item) in instances.iter().enumerate() {
        super::profile::instance(item.id().raw(), "prepare.begin");
        // Record sub-stages for the first instance without more serial I/O.
        let mark = |phase| {
            if index == 0 {
                super::profile::mark(phase);
            }
        };
        mark("instance.prepare.begin");
        let assignment = assignments[index];
        let memory = item.memory();
        let seed = memory.seed().expect("shared image required by loader");
        let bias = memory.bias();
        let size = item.memory().size();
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
                physical_pointer::<u64>(crate::mm::image::r0_root()).add(256),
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
        mark("instance.tables.end");
        let table_offset = (crate::MAX_CPUS * size_of::<LinuxBootInfo>()) as u64;
        let shared = physical_pointer::<SharedSegment>(bias + INFO_OFFSET + table_offset);
        // Include the shared kernel control page in both address conversions.
        unsafe {
            shared.write(SharedSegment {
                offset: CACHE_VA - R3_DIRECT_BASE,
                bytes: PAGE,
                physical: seed.state,
            })
        };
        let mut shared_count = 1;
        for segment in seed.segments[..seed.segment_count].iter().flatten() {
            mark("instance.segment.begin");
            let bytes = (segment.memory_size + PAGE - 1) & !(PAGE - 1);
            let readonly = segment.flags & PF_WRITE == 0;
            let cow = crate::instance::image::pages::deferred(segment);
            let physical = if readonly {
                let info = seed.shared(segment);
                unsafe { shared.add(shared_count).write(info) };
                shared_count += 1;
                seed.physical(segment)
            } else if cow {
                seed.physical(segment)
            } else {
                let target = bias + segment.physical_address;
                unsafe {
                    copy_nonoverlapping(
                        physical_pointer::<u8>(seed.physical(segment)),
                        physical_pointer::<u8>(target),
                        bytes as usize,
                    );
                }
                target
            };
            mark("instance.segment.copied");
            unsafe {
                mapper.map(
                    R3_DIRECT_BASE + segment.physical_address,
                    physical,
                    physical + bytes,
                    P | U
                        | if cow {
                            crate::instance::image::pages::COW
                        } else if readonly {
                            0
                        } else {
                            W
                        }
                        | if segment.flags & PF_EXECUTE == 0 {
                            NX
                        } else {
                            0
                        },
                );
            }
            mark("instance.segment.mapped");
        }
        mark("instance.image.end");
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
            mapper.map(CACHE_VA, seed.state, seed.state + PAGE, P | W | U | NX);
            mapper.map(
                R3_DIRECT_BASE + STACK_OFFSET,
                bias + STACK_OFFSET,
                bias + STACK_OFFSET + assignment.r0cpu_mask.count_ones() as u64 * STACK_SIZE,
                P | W | U | NX,
            );
        }
        mark("instance.maps.end");
        assert!(table_offset + shared_count as u64 * size_of::<SharedSegment>() as u64 <= PAGE);
        let mut info = LinuxBootInfo {
            cpu_count: assignment.r0cpu_mask.count_ones(),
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
        if let Some((seconds, tsc)) = crate::io::rtc::boot_sample(info.tsc_hz) {
            info.rtc_seconds = seconds;
            info.rtc_tsc = tsc;
        }
        mark("instance.rtc.end");
        let output = physical_pointer::<LinuxBootInfo>(bias + INFO_OFFSET);
        for cpu_id in 0..info.cpu_count {
            unsafe {
                output
                    .add(cpu_id as usize)
                    .write(LinuxBootInfo { cpu_id, ..info });
            }
        }
        mark("instance.info.end");
        super::profile::instance(item.id().raw(), "prepare.end");
        crate::println!(
            "[gflux-monitor] instance {} ready: r0cpu_mask={:#x} seed_ro_bytes={} bias={:#x} root={:#x} RAM={:#x}+{:#x}",
            index + 1,
            assignment.r0cpu_mask,
            seed.readonly_bytes,
            bias,
            pt_start,
            pool_start,
            pool_size
        );
    }
    let entry = instances[0].memory().entry();
    let outputs = arena.array(instances.len(), |index| instances[index].output());
    let endpoint_count = instances
        .iter()
        .map(|i| i.cpu_mask().count_ones() as usize)
        .sum();
    let mut endpoints = instances.iter().flat_map(|i| {
        (0..crate::MAX_CPUS).filter_map(move |worker| i.cpu(worker).map(|cpu| &cpu.state))
    });
    let timers = arena.array(endpoint_count, |_| endpoints.next().unwrap());
    crate::instance::publish(Runtime::many(
        instances,
        shared_mode,
        pci_owners,
        outputs,
        timers,
        arena.freeze(),
    ));
    crate::sidecar::timer::enable_linux_timers(crate::cpu::tsc_hz());
    Some(entry)
}
