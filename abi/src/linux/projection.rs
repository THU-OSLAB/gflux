//! Application page-table and fork projection requests.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PrepareForkFaults {
    pub proc_key: u32,
    pub flags: u32,
    pub pgd: u64,
    pub memory_start: u64,
    pub memory_end: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct Range {
    pub start: u64,
    pub end: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct BindForkProjection {
    pub proc_key: u32,
    pub nr_ranges: u32,
    pub pgd: u64,
    pub memory_start: u64,
    pub memory_end: u64,
    pub ranges: u64,
}

const _: () = assert!(size_of::<Range>() == 16);
const _: () = assert!(size_of::<BindForkProjection>() == 40);
