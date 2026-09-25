//! Boot-root activation checks, with private access to TLB instructions.
use super::*;
use core::ptr::copy_nonoverlapping;
use gflux_r0::address_space::AddressSpaceTable;

const PAGE_TABLE_ENTRIES: usize = 512;
const ALTERNATE_PCID: u16 = 1;
const SELF_TEST_OWNER: u64 = 1;
const SELF_TEST_VCPU: u8 = 0;
unsafe extern "C" {
    static pml4_table: u64;
    static mut alternate_pml4_table: u64;
}

pub(crate) fn run() -> TlbCapabilities {
    let caps = capabilities();
    let original_root = read_cr3() & CR3_ROOT_MASK;
    let alternate_root =
        gflux_r0::layout::kernel_physical(core::ptr::addr_of_mut!(alternate_pml4_table) as u64);

    unsafe {
        copy_nonoverlapping(
            core::ptr::addr_of!(pml4_table),
            core::ptr::addr_of_mut!(alternate_pml4_table),
            PAGE_TABLE_ENTRIES,
        );
    }

    let spaces = AddressSpaceTable::<2>::new();
    let original = spaces
        .create(SELF_TEST_OWNER, original_root)
        .expect("failed to create original address space");
    let alternate = spaces
        .create(SELF_TEST_OWNER, alternate_root)
        .expect("failed to create alternate address space");

    if caps.pcid {
        enable_pcid();
    }
    let alternate_frame = spaces
        .activate(alternate, SELF_TEST_VCPU)
        .expect("failed to activate alternate address space");
    unsafe { load_cr3(alternate_frame, if caps.pcid { ALTERNATE_PCID } else { 0 }) };
    assert_eq!(read_cr3() & CR3_ROOT_MASK, alternate_root);
    spaces.deactivate(alternate, SELF_TEST_VCPU).unwrap();

    let original_frame = spaces
        .activate(original, SELF_TEST_VCPU)
        .expect("failed to reactivate original address space");
    unsafe { load_cr3(original_frame, ORIGINAL_PCID) };
    assert_eq!(read_cr3() & CR3_ROOT_MASK, original_root);
    spaces.deactivate(original, SELF_TEST_VCPU).unwrap();

    if caps.pcid && caps.invpcid {
        invalidate_pcid(ALTERNATE_PCID);
    }
    spaces.destroy(alternate).unwrap();
    spaces.destroy(original).unwrap();
    caps
}
