//! Dynamically allocated resident contexts. Workers retain only a current
//! pointer and an admitted directory; there is no VM-wide two-slot identity.
use crate::{MAX_CPUS, boot_pool::BootPool, percpu::Affine, smp};
use core::alloc::Layout;
use core::sync::atomic::{AtomicPtr, AtomicUsize, Ordering};
use gflux_r0::layout::{direct_address, physical_pointer};
use gflux_r0::return_path::Registration;

pub(crate) struct Resident {
    pub(crate) state: smp::InstanceCpuState,
    pub(crate) local: Affine<smp::LocalState>,
    pub(crate) active: Affine<u64>,
    pub(crate) returns: Affine<Option<Registration>>,
    pub(crate) saved: Affine<crate::elastic::Resident>,
    pub(crate) xstate: u64,
    pub(crate) pcid: Affine<gflux_r0::pcid::PcidCache<8>>,
    pub(crate) pcid_base: Option<u16>,
}
impl Resident {
    pub(crate) fn new(pool: &mut BootPool, cpu: usize, slot: usize) -> Self {
        let pa = pool.alloc(Layout::from_size_align(4096, 4096).unwrap(), true);
        let state = smp::InstanceCpuState::new();
        state.set_worker(cpu);
        Self {
            state,
            local: Affine::new(smp::LocalState::new()),
            active: Affine::new(0),
            returns: Affine::new(None),
            saved: Affine::new(crate::elastic::Resident::new()),
            xstate: direct_address(pa),
            pcid: Affine::new(gflux_r0::pcid::PcidCache::new()),
            pcid_base: gflux_r0::pcid::resident_base(slot),
        }
    }
    pub(crate) fn owner(&self) -> u64 {
        self.state.owner()
    }
}
pub(crate) struct Directory {
    entries: AtomicPtr<*const Resident>,
    len: AtomicUsize,
    current: AtomicPtr<Resident>,
    slot: AtomicUsize,
}
crate::percpu::def_percpu! { shared static DIRECTORY:Directory=Directory { entries:AtomicPtr::new(core::ptr::null_mut()),len:AtomicUsize::new(0),current:AtomicPtr::new(core::ptr::null_mut()),slot:AtomicUsize::new(0) }; }

pub(crate) fn current() -> Option<&'static Resident> {
    unsafe { DIRECTORY.current().current.load(Ordering::Relaxed).as_ref() }
}
pub(crate) fn remote_current(cpu: usize) -> Option<&'static Resident> {
    unsafe {
        DIRECTORY
            .remote(cpu)
            .current
            .load(Ordering::Acquire)
            .as_ref()
    }
}
pub(crate) fn slot() -> usize {
    DIRECTORY.current().slot.load(Ordering::Relaxed)
}
pub(crate) fn entries(cpu: usize) -> &'static [*const Resident] {
    let d = unsafe { DIRECTORY.remote(cpu) };
    let n = d.len.load(Ordering::Acquire);
    if n == 0 {
        return &[];
    }
    unsafe { core::slice::from_raw_parts(d.entries.load(Ordering::Relaxed), n) }
}
pub(crate) fn local_entries() -> &'static [*const Resident] {
    entries(smp::local_state().id())
}
pub(crate) fn get(slot: usize) -> &'static Resident {
    let ptr = local_entries()[slot];
    unsafe { &*ptr }
}
pub(crate) fn select(slot: usize) {
    let d = DIRECTORY.current();
    let value = get(slot);
    d.slot.store(slot, Ordering::Relaxed);
    d.current
        .store(core::ptr::from_ref(value).cast_mut(), Ordering::Release);
}
/// BSP-only publication, after all routes have been validated and before R3
/// start. The worker owns each local cell for the whole resident lifetime.
pub(crate) fn install(pool: &mut BootPool) {
    for cpu in 0..MAX_CPUS {
        let count = crate::instance::all()
            .iter()
            .filter(|i| i.cpu_mask() & (1 << cpu) != 0)
            .count();
        if count == 0 {
            continue;
        }
        let layout = Layout::array::<*const Resident>(count).unwrap();
        let pa = pool.alloc(layout, false);
        let pointers = physical_pointer::<*const Resident>(pa);
        let mut at = 0;
        for instance in crate::instance::all() {
            if instance.cpu_mask() & (1 << cpu) == 0 {
                continue;
            }
            let value = Resident::new(pool, cpu, at);
            let resident = pool.value(value);
            instance.publish_resident(cpu, resident);
            unsafe {
                pointers.add(at).write(core::ptr::from_ref(resident));
            }
            at += 1;
        }
        let d = unsafe { DIRECTORY.remote(cpu) };
        d.entries.store(pointers, Ordering::Relaxed);
        d.current
            .store(unsafe { (*pointers).cast_mut() }, Ordering::Relaxed);
        d.slot.store(0, Ordering::Relaxed);
        d.len.store(count, Ordering::Release);
    }
}
