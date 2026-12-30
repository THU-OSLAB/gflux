//! The shadow module's device. Each open file is one guest instance.
pub const DEVICE_PATH: &str = "/dev/gflux";

/// Wire layout of `struct gflux_vmalloc_map` in `gflux/mmap.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct VmallocMap {
    pub va: u64,
    pub hva: u64,
    pub nr: u32,
    pub prot: u32,
}

/// Wire layout of `struct gflux_pte_batch` in `gflux/mmap.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteBatch {
    pub ops: u64,
    pub count: u32,
    pub aspace_id: u32,
}

/// Wire layout of `struct gflux_host_event` in `gflux/abi.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct HostEvent {
    pub fd: u32,
    pub events: u32,
    pub cpu: u32,
    pub vector: u32,
}

/// Wire layout of `struct gflux_ready_event` in `gflux/abi.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct ReadyEvent {
    pub fd: u32,
    pub events: u32,
}

/// Wire layout of `struct gflux_ready_batch` in `gflux/abi.h`.
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct ReadyBatch {
    pub records: [ReadyEvent; 16],
}

// x86-64 _IO, _IOW and _IOR encodings matching `GFLUX_DEV_IO_BASE = 'G'` in gflux/{abi,switcher}.h.
const DEVICE: u32 = b'G' as u32;

const fn ioc(dir: u32, nr: u32, size: usize) -> u32 {
    assert!(nr <= 0xff);
    assert!(size < (1 << 14));
    (dir << 30) | ((size as u32) << 16) | (DEVICE << 8) | nr
}

const fn io(nr: u32) -> u32 {
    ioc(0, nr, 0)
}

const fn iow<T>(nr: u32) -> u32 {
    ioc(1, nr, size_of::<T>())
}

const fn ior<T>(nr: u32) -> u32 {
    ioc(2, nr, size_of::<T>())
}

/// Set the RAM window before installing the runtime filter.
pub const REGISTER_RAM: u32 = io(0x46);

/// Exact requests available to the guest on its own control descriptor.
pub const GUEST_REQUESTS: &[u32] = &[
    iow::<PteBatch>(0x47),                     // PTE_BATCH
    io(0x49),                                  // ASPACE_CREATE
    io(0x4a),                                  // ASPACE_DESTROY
    iow::<VmallocMap>(0x4c),                   // MAP_VMALLOC
    iow::<HostEvent>(0x4d),                    // EVENT_BIND
    iow::<HostEvent>(0x4e),                    // EVENT_UNBIND
    ior::<ReadyBatch>(0x4f),                   // EVENT_TAKE
    iow::<super::switcher::ThreadState>(0x50), // THREAD_STATE
    iow::<ReadyEvent>(0x51),                   // EVENT_ARM
    io(0x52),                                  // HALT
    io(0x53),                                  // POST
    io(0x54),                                  // TIMER
];

const _: () = {
    assert!(size_of::<VmallocMap>() == 24);
    assert!(size_of::<PteBatch>() == 16);
    assert!(size_of::<HostEvent>() == 16);
    assert!(size_of::<ReadyEvent>() == 8);
    assert!(size_of::<ReadyBatch>() == 128);
};
