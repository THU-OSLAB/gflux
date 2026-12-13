//! Application page-table operation carried in the switcher state page.

pub const PTE_MAX_ENTRIES: usize = 16;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteOp {
    pub va: u64,
    pub nr: u64,
    pub hva: u64,
    pub epoch: u64,
    pub prot: u32,
    pub kind: u32,
    pub status: i32,
    pub pad: u32,
}

const _: () = assert!(size_of::<PteOp>() == 48);
