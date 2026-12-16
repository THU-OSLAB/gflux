//! The shadow module's device. Each open file is one guest instance.
pub const DEVICE_PATH: &str = "/dev/gflux";

// x86-64 _IO, _IOW and _IOR encodings from gflux/{abi,switcher}.h.
// The existing type field is 0x1000. Preserve its full shifted value.
const DEVICE: u32 = 0x1000 << 8;
const WRITE: u32 = DEVICE | (1 << 30);
const READ: u32 = DEVICE | (2 << 30);
const THREAD_BYTES: u32 = size_of::<super::switcher::ThreadState>() as u32;

/// Set the RAM window before installing the runtime filter.
pub const REGISTER_RAM: u32 = DEVICE | 0x46;

/// Exact requests available to the guest on its own control descriptor.
pub const GUEST_REQUESTS: &[u32] = &[
    WRITE | (16 << 16) | 0x47,           // PTE_BATCH
    DEVICE | 0x49,                       // ASPACE_CREATE
    DEVICE | 0x4a,                       // ASPACE_DESTROY
    DEVICE | 0x4c,                       // MAP_VMALLOC
    WRITE | (16 << 16) | 0x4d,           // EVENT_BIND
    WRITE | (16 << 16) | 0x4e,           // EVENT_UNBIND
    READ | (128 << 16) | 0x4f,           // EVENT_TAKE
    WRITE | (THREAD_BYTES << 16) | 0x50, // THREAD_STATE
    WRITE | (8 << 16) | 0x51,            // EVENT_ARM
    DEVICE | 0x52,                       // HALT
    DEVICE | 0x53,                       // POST
    DEVICE | 0x54,                       // TIMER
];
