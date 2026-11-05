//! R3 ownership and immutable deployment registry, independent of a VMM.
pub(crate) mod cpu;
pub(crate) mod image;
pub(crate) mod memory;
pub(crate) mod registration;
use crate::abi::instance::InstanceId;
use crate::abi::{GATE_INVALID_ARGUMENT, GATE_PERMISSION_DENIED, GATE_SUCCESS};
use crate::boot::ArenaBacking;
use crate::io::console::Output;
use crate::sync::OnceValue;
use core::sync::atomic::{AtomicU8, Ordering};
use cpu::InstanceCpu;
pub(crate) use memory::InstanceMemory;

pub(crate) struct Instance {
    id: InstanceId,
    memory: InstanceMemory,
    cpu_mask: u64,
    mpk: AtomicU8,
    console: &'static Output,
    cpus: OnceValue<&'static [&'static InstanceCpu]>,
}

impl Instance {
    pub(crate) fn new(
        id: InstanceId,
        memory: InstanceMemory,
        cpu_mask: u64,
        console: &'static Output,
    ) -> Self {
        Self {
            id,
            memory,
            cpu_mask,
            mpk: AtomicU8::new(0),
            console,
            cpus: OnceValue::new(),
        }
    }

    pub(crate) fn id(&self) -> InstanceId {
        self.id
    }

    pub(crate) fn cpu_mask(&self) -> u64 {
        self.cpu_mask
    }

    pub(crate) fn memory(&self) -> &InstanceMemory {
        &self.memory
    }

    pub(crate) fn cpu(&self, worker: usize) -> Option<&'static InstanceCpu> {
        // Sparse physical placement is converted directly to dense logical ID.
        // No registry scan enters syscall or IRQ paths.
        if worker >= crate::MAX_CPUS || self.cpu_mask & (1 << worker) == 0 {
            return None;
        }
        let logical = (self.cpu_mask & ((1 << worker) - 1)).count_ones() as usize;
        self.cpus.get()?.get(logical).copied()
    }

    pub(crate) fn install_cpus(&self, cpus: &'static [&'static InstanceCpu]) {
        assert!(
            self.cpus.publish(cpus).is_ok(),
            "instance CPUs already installed"
        );
    }

    pub(crate) fn output(&self) -> &Output {
        self.console
    }

    pub(crate) fn mpk_filter(&self) -> bool {
        self.mpk.load(Ordering::Acquire) != 1
    }

    pub(crate) fn configure_mpk(&self, requested: u8) -> Result<(), u8> {
        self.mpk
            .compare_exchange(0, requested, Ordering::AcqRel, Ordering::Acquire)
            .map(|_| ())
    }
}

pub(crate) struct Runtime {
    instances: &'static [Instance],
    shared: bool,
    shared_image: bool,
    pci_owners: [u64; 256],
    outputs: &'static [&'static Output],
    timers: &'static [&'static cpu::Endpoint],
    _backing: Option<ArenaBacking>,
}

impl Runtime {
    pub(crate) fn many(
        instances: &'static [Instance],
        shared: bool,
        pci_owners: [u64; 256],
        outputs: &'static [&'static Output],
        timers: &'static [&'static cpu::Endpoint],
        backing: ArenaBacking,
    ) -> Self {
        assert!(
            backing.contains(instances) && backing.contains(outputs) && backing.contains(timers),
            "runtime directory outside pinned boot storage"
        );
        Self {
            instances,
            shared,
            shared_image: true,
            pci_owners,
            outputs,
            timers,
            _backing: Some(backing),
        }
    }

    pub(crate) fn single(instance: Instance) -> Self {
        assert!(SINGLE_INSTANCE.publish(instance).is_ok());
        Self {
            instances: core::slice::from_ref(SINGLE_INSTANCE.get().unwrap()),
            shared: false,
            shared_image: false,
            pci_owners: [1; 256],
            outputs: &[],
            timers: &[],
            _backing: None,
        }
    }

    pub(crate) fn all(&self) -> &'static [Instance] {
        self.instances
    }

    fn instance(&self, id: InstanceId) -> Option<&'static Instance> {
        self.instances.get(id.index())
    }

    pub(crate) fn shared(&self) -> bool {
        self.shared
    }

    pub(crate) fn has_shared_image(&self) -> bool {
        self.shared_image
    }

    pub(crate) fn outputs(&self) -> &'static [&'static Output] {
        self.outputs
    }

    pub(crate) fn timers(&self) -> &'static [&'static cpu::Endpoint] {
        self.timers
    }

    pub(crate) fn worker_mask(&self) -> u64 {
        self.instances.iter().fold(0, |mask, i| mask | i.cpu_mask)
    }
}
// Single-image boot reuses the existing console and worker storage, so unifying
// memory ownership adds neither an RW template nor a per-worker allocation.
static SINGLE_INSTANCE: OnceValue<Instance> = OnceValue::new();
static RUNTIME: OnceValue<Runtime> = OnceValue::new();
pub(crate) fn publish(runtime: Runtime) {
    assert!(
        RUNTIME.publish(runtime).is_ok(),
        "runtime already published"
    );
}

pub(crate) fn runtime() -> Option<&'static Runtime> {
    RUNTIME.get()
}

pub(crate) fn all() -> &'static [Instance] {
    runtime().map_or(&[], Runtime::all)
}

pub(crate) fn lookup(owner: u64) -> Option<&'static Instance> {
    runtime()?.instance(InstanceId::new(owner)?)
}

pub(crate) fn current() -> Option<&'static Instance> {
    crate::sched::current()
        .map(|cpu| cpu.instance())
        .or_else(|| lookup(current_owner()))
}

pub fn current_owner() -> u64 {
    crate::entry::notify::syscall_state().owner()
}

pub(crate) fn cpu(owner: u64, worker: usize) -> Option<&'static InstanceCpu> {
    lookup(owner)?.cpu(worker)
}
// Bootstrap hardware probes have no instance. This mode test is only used
// for their stack/handoff boundary; runtime memory queries use one descriptor.
pub fn shared_image() -> bool {
    runtime().is_some_and(Runtime::has_shared_image)
}

pub fn elastic_enabled() -> bool {
    runtime().is_some_and(Runtime::shared)
}

pub fn pci_allowed(bdf: u64) -> bool {
    runtime().is_none_or(|r| {
        bdf < 256 && current_owner() != 0 && r.pci_owners[bdf as usize] == current_owner()
    })
}

pub fn root_for(owner: u64) -> Option<u64> {
    lookup(owner).map(|i| i.memory.root())
}

pub fn kernel_root() -> u64 {
    current().map_or_else(crate::mm::image::r0_root, |i| i.memory.root())
}

pub fn boot_stack(cpu: usize) -> u64 {
    assert!(lookup(crate::cpu::smp::owner_of(cpu)).is_some());
    crate::mm::layout::R3_DIRECT_BASE
        + memory::layout::STACK_OFFSET
        + (crate::cpu::smp::r3cpu_of(cpu) + 1) * memory::layout::STACK_SIZE
}

pub fn start_all() {
    crate::boot::profile::mark("instances.ready");
    crate::boot::profile::dump();
    let mut assigned = 0;
    for item in all() {
        assigned |= item.cpu_mask();
        crate::entry::notify::start_linux(
            item.id.raw(),
            item.memory.entry(),
            crate::mm::layout::R3_DIRECT_BASE + memory::layout::INFO_OFFSET,
            item.cpu_mask(),
        );
    }
    crate::cpu::smp::park_unused(
        crate::cpu::smp::online_mask()
            & !assigned
            & !(1 << crate::cpu::lapic::LocalApic::current().id()),
    );
}

// One admitted R3 Linux instance owns the r0cpu assignment. Keep its MPK policy
// in R0, not in writable R3 TLS. The unconfigured state filters by default.
#[repr(u8)]
#[derive(Clone, Copy, Eq, PartialEq)]
enum MpkMode {
    Off = 1,
    On,
}

pub(crate) fn linux_mpk_filter() -> bool {
    current().is_none_or(Instance::mpk_filter)
}

pub(crate) fn configure_linux_mpk(enabled: u64) -> i64 {
    let requested = match enabled {
        0 => MpkMode::Off,
        1 if crate::cpu::pkru::supported() => MpkMode::On,
        _ => return GATE_INVALID_ARGUMENT,
    };
    let Some(instance) = current() else {
        return GATE_PERMISSION_DENIED;
    };
    let result = instance.configure_mpk(requested as u8);
    match result {
        Ok(_) => {
            crate::println!(
                "[gflux-monitor] Linux instance MPK filter: {}",
                if requested == MpkMode::On {
                    "on"
                } else {
                    "off"
                }
            );
            GATE_SUCCESS
        }
        Err(existing) if existing == requested as u8 => GATE_SUCCESS,
        Err(_) => GATE_PERMISSION_DENIED,
    }
}
