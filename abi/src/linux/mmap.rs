//! Host alias requests.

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

const _: () = assert!(size_of::<AliasArgs>() == 64);
