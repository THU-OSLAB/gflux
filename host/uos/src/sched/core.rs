//! Each VM CPU owns its admitted guest CPUs and current selection.
use core::sync::atomic::{AtomicUsize, Ordering};

use crate::sync::once::OnceValue;
use crate::{MAX_CPUS, boot::BootArena, instance::cpu::InstanceCpu};

struct Core {
    cpus: OnceValue<&'static [&'static InstanceCpu]>,
    current: AtomicUsize,
    boot: BootCpu,
    tlb: crate::mm::shootdown::TlbMailbox,
}

impl Core {
    const fn new() -> Self {
        Self {
            cpus: OnceValue::new(),
            current: AtomicUsize::new(0),
            boot: BootCpu::new(),
            tlb: crate::mm::shootdown::TlbMailbox::new(),
        }
    }

    fn entries(&self) -> &'static [&'static InstanceCpu] {
        self.cpus.get().copied().unwrap_or(&[])
    }

    fn current(&self) -> Option<&'static InstanceCpu> {
        self.entries()
            .get(self.current.load(Ordering::Acquire))
            .copied()
    }
}
crate::cpu::percpu::def_percpu! {
    shared static CORE: Core = Core::new();
}

pub(crate) fn current() -> Option<&'static InstanceCpu> {
    CORE.current().current()
}

pub(crate) fn remote_current(cpu: usize) -> Option<&'static InstanceCpu> {
    unsafe { CORE.remote(cpu) }.current()
}

pub(crate) fn entries(cpu: usize) -> &'static [&'static InstanceCpu] {
    unsafe { CORE.remote(cpu) }.entries()
}

pub(crate) fn local_entries() -> &'static [&'static InstanceCpu] {
    CORE.current().entries()
}

pub(crate) fn install(arena: &mut BootArena, instances: &'static [crate::instance::Instance]) {
    // Build instance-owned directories first; VM CPU order determines PCID slots.
    let mut slots = [0; MAX_CPUS];
    for instance in instances {
        let mut mask = instance.cpu_mask();
        let cpu_pa = arena.alloc(
            core::alloc::Layout::array::<&InstanceCpu>(mask.count_ones() as usize).unwrap(),
            false,
        );
        let pointers = crate::mm::layout::physical_pointer::<&InstanceCpu>(cpu_pa);
        let mut logical = 0;
        while mask != 0 {
            let vm_cpu = mask.trailing_zeros() as usize;
            mask &= mask - 1;
            let value = InstanceCpu::new(arena, instance, vm_cpu, slots[vm_cpu]);
            let cpu = arena.value(value);
            unsafe {
                pointers.add(logical).write(cpu);
            }
            logical += 1;
            slots[vm_cpu] += 1;
        }
        let cpus = unsafe { core::slice::from_raw_parts(pointers, logical) };
        instance.install_cpus(cpus);
    }
    for (vm_cpu, &count) in slots.iter().enumerate() {
        if count == 0 {
            continue;
        }
        let mut items = instances.iter().filter_map(|instance| instance.cpu(vm_cpu));
        let cpus = arena.array(count, |_| items.next().unwrap());
        assert!(unsafe { CORE.remote(vm_cpu) }.cpus.publish(cpus).is_ok());
    }
}

struct BootCpu {
    endpoint: crate::instance::cpu::Endpoint,
    active: crate::cpu::percpu::Affine<u64>,
}

impl BootCpu {
    const fn new() -> Self {
        Self {
            endpoint: crate::instance::cpu::Endpoint::new(),
            active: crate::cpu::percpu::Affine::new(0),
        }
    }
}

pub(crate) fn boot_endpoint() -> &'static crate::instance::cpu::Endpoint {
    &CORE.current().boot.endpoint
}

pub(crate) fn remote_boot_endpoint(vm_cpu: usize) -> &'static crate::instance::cpu::Endpoint {
    &unsafe { CORE.remote(vm_cpu) }.boot.endpoint
}

pub(crate) fn boot_active() -> crate::cpu::percpu::LocalGuard<'static, u64> {
    unsafe { CORE.current().boot.active.access() }
}

pub(crate) fn tlb_mailbox(vm_cpu: usize) -> &'static crate::mm::shootdown::TlbMailbox {
    &unsafe { CORE.remote(vm_cpu) }.tlb
}
