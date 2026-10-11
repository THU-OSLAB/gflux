use crate::MAX_CPUS;

pub const USER_DATA_SELECTOR: u64 = 0x1b;
pub const USER_CODE_SELECTOR: u64 = 0x23;

const GDT_NULL: u64 = 0;
const GDT_KERNEL_CODE64: u64 = 0x00af_9a00_0000_ffff;
const GDT_KERNEL_DATA64: u64 = 0x00af_9200_0000_ffff;
const GDT_USER_DATA64: u64 = 0x00cf_f200_0000_ffff;
const GDT_USER_CODE64: u64 = 0x00af_fa00_0000_ffff;
const TSS_TYPE_AVAILABLE_PRESENT: u64 = 0x89;
const TSS_BASE_LOW_MASK: u64 = 0x00ff_ffff;
const SEGMENT_LIMIT_LOW_MASK: u64 = 0xffff;
const SEGMENT_LIMIT_HIGH_MASK: u64 = 0xf;
const BASE_MIDDLE_MASK: u64 = 0xff;
const BASE_LOW_SHIFT: u32 = 16;
const TSS_ACCESS_SHIFT: u32 = 40;
const SEGMENT_LIMIT_HIGH_SHIFT: u32 = 48;
const BASE_MIDDLE_SHIFT: u32 = 56;

#[repr(C, packed)]
struct TaskStateSegment {
    reserved0: u32,
    rsp: [u64; 3],
    reserved1: u64,
    ist: [u64; 7],
    reserved2: u64,
    reserved3: u16,
    iomap_base: u16,
}

impl TaskStateSegment {
    const fn new() -> Self {
        Self {
            reserved0: 0,
            rsp: [0; 3],
            reserved1: 0,
            ist: [0; 7],
            reserved2: 0,
            reserved3: 0,
            iomap_base: size_of::<Self>() as u16,
        }
    }
}

#[repr(C, align(16))]
struct Gdt([u64; 7]);

#[repr(C, packed)]
pub(crate) struct DescriptorTablePointer {
    pub(crate) limit: u16,
    pub(crate) base: u64,
}

static mut CPU_TSS: [TaskStateSegment; MAX_CPUS] = [const { TaskStateSegment::new() }; MAX_CPUS];
static mut CPU_GDT: [Gdt; MAX_CPUS] = [const { Gdt([0; 7]) }; MAX_CPUS];

unsafe extern "C" {
    fn gflux_load_gdt(pointer: *const DescriptorTablePointer);
}

#[inline(never)]
pub unsafe fn init_cpu(cpu: usize, kernel_stack_top: u64) {
    assert!(cpu < MAX_CPUS);
    let tss = unsafe {
        core::ptr::addr_of_mut!(CPU_TSS)
            .cast::<TaskStateSegment>()
            .add(cpu)
    };
    let gdt = unsafe { core::ptr::addr_of_mut!(CPU_GDT).cast::<Gdt>().add(cpu) };

    unsafe {
        core::ptr::addr_of_mut!((*tss).rsp)
            .cast::<u64>()
            .write(kernel_stack_top)
    };

    let tss_base = tss as u64;
    let tss_limit = (size_of::<TaskStateSegment>() - 1) as u64;
    let tss_low = (tss_limit & SEGMENT_LIMIT_LOW_MASK)
        | ((tss_base & TSS_BASE_LOW_MASK) << BASE_LOW_SHIFT)
        | (TSS_TYPE_AVAILABLE_PRESENT << TSS_ACCESS_SHIFT)
        | (((tss_limit >> BASE_LOW_SHIFT) & SEGMENT_LIMIT_HIGH_MASK) << SEGMENT_LIMIT_HIGH_SHIFT)
        | (((tss_base >> 24) & BASE_MIDDLE_MASK) << BASE_MIDDLE_SHIFT);

    unsafe {
        (*gdt).0 = [
            GDT_NULL,
            GDT_KERNEL_CODE64,
            GDT_KERNEL_DATA64,
            GDT_USER_DATA64,
            GDT_USER_CODE64,
            tss_low,
            tss_base >> 32,
        ];
    }

    let pointer = DescriptorTablePointer {
        limit: (size_of::<Gdt>() - 1) as u16,
        base: gdt as u64,
    };

    unsafe { gflux_load_gdt(&pointer) };
}

const _: () = assert!(size_of::<TaskStateSegment>() == 104);

pub(crate) const KERNEL_CODE_SELECTOR: u16 = 0x08;
