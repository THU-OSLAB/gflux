//! Guest kernel vmalloc and application page-table requests.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct VmallocMap {
    pub va: u64,
    pub hva: u64,
    pub nr: u32,
    pub prot: u32,
}

pub const MM_FEATURE_LOCAL_REVOKE: u64 = 2;
pub const LOCAL_REVOKE_PAGES: usize = 16;
pub const PTE_MAX_ENTRIES: usize = 16;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteBatch {
    pub ops: u64,
    pub epoch: u64,
    pub count: u32,
    pub aspace_id: u32,
}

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

pub const PTE_OP_MODIFY: u32 = 1;
pub const PTE_OP_REVOKE: u32 = 2;

const _: () = {
    assert!(size_of::<VmallocMap>() == 24);
    assert!(size_of::<PteBatch>() == 24);
    assert!(size_of::<PteOp>() == 48);
};
