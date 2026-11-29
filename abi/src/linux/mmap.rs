//! Host alias and application page-table requests.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AliasReserveArgs {
    pub user_va: u64,
    pub len: u64,
    pub flags: u32,
    pub pad: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AliasArgs {
    pub user_va: u64,
    pub src_va: u64,
    pub nr: u64,
    pub prot: u32,
    pub flags: u32,
    pub pad: u32,
    pub expected_pte_addr: u64,
    pub expected_pte: u64,
    pub expected_pte_mask: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct KernelUnaliasArgs {
    pub user_va: u64,
    pub nr: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct UnaliasArgs {
    pub user_va: u64,
    pub nr: u64,
    pub proc_key: u32,
    pub pad: u32,
}

pub const PTE_MAX_ENTRIES: usize = 16;

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct PteBatch {
    pub entries: u64,
    pub epoch: u64,
    pub count: u32,
    pub proc_key: u32,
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
    assert!(size_of::<AliasArgs>() == 64);
    assert!(size_of::<PteBatch>() == 24);
    assert!(size_of::<PtePublishEntry>() == 24);
    assert!(size_of::<PteRevokeEntry>() == 16);
};
