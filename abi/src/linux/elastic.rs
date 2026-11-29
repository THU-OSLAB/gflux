//! Requests and responses for a memory-backing domain.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Create {
    pub nr_extents: u32,
    pub flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Extent {
    pub index: u32,
    pub reserved: u32,
    pub generation: u64,
    pub state: u32,
    pub resident_pages: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Info {
    pub nr_extents: u32,
    pub extent_shift: u32,
    pub resident_pages: u64,
    pub commits: u64,
    pub decommits: u64,
    pub busy: u64,
    pub faults: u64,
    pub denied_faults: u64,
}
