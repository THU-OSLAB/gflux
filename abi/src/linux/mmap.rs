//! Memory-map queries and host alias requests.

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct BaseMap {
    pub start: u64,
    pub end: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct SmapsStats {
    pub start: u64,
    pub end: u64,
    pub size: u64,
    pub resident: u64,
    pub pss: u64,
    pub pss_dirty: u64,
    pub pss_anon: u64,
    pub pss_file: u64,
    pub pss_shmem: u64,
    pub shared_clean: u64,
    pub shared_dirty: u64,
    pub private_clean: u64,
    pub private_dirty: u64,
    pub referenced: u64,
    pub anonymous: u64,
    pub ksm: u64,
    pub lazyfree: u64,
    pub anonymous_thp: u64,
    pub shmem_thp: u64,
    pub file_thp: u64,
    pub shared_hugetlb: u64,
    pub private_hugetlb: u64,
    pub swap: u64,
    pub swap_pss: u64,
    pub locked: u64,
    pub nr_vmas: u32,
    pub proc_key: i32,
}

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

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct BaseMaps {
    pub maps: u64,
    pub capacity: u32,
    pub nr: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct AppMaps {
    pub maps: u64,
    pub capacity: u32,
    pub nr: u32,
    pub proc_key: i32,
}

const _: () = assert!(size_of::<AliasArgs>() == 64);
const _: () = assert!(size_of::<SmapsStats>() == 208);
