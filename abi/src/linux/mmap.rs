//! Guest kernel vmalloc and application page-table requests.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct VmallocMap {
    pub va: u64,
    pub hva: u64,
    pub nr: u32,
    pub prot: u32,
}

pub const PTE_MAX_ENTRIES: usize = 16;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteBatch {
    pub entries: u64,
    pub epoch: u64,
    pub count: u32,
    pub aspace_id: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PtePublishEntry {
    pub va: u64,
    pub hva: u64,
    pub nr: u32,
    pub prot: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteRevokeEntry {
    pub va: u64,
    pub nr: u64,
}

const _: () = {
    assert!(size_of::<VmallocMap>() == 24);
    assert!(size_of::<PteBatch>() == 24);
    assert!(size_of::<PtePublishEntry>() == 24);
    assert!(size_of::<PteRevokeEntry>() == 16);
};
