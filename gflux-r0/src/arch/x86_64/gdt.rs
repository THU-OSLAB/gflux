use core::arch::asm;

const MAX_CPUS: usize = 16;
const KERNEL_CODE: u16 = 0x08;
const KERNEL_DATA: u16 = 0x10;
const TSS_SELECTOR: u16 = 0x28;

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
struct DescriptorTablePointer {
    limit: u16,
    base: u64,
}

static mut CPU_TSS: [TaskStateSegment; MAX_CPUS] = [const { TaskStateSegment::new() }; MAX_CPUS];
static mut CPU_GDT: [Gdt; MAX_CPUS] = [const { Gdt([0; 7]) }; MAX_CPUS];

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
    let tss_low = (tss_limit & 0xffff)
        | ((tss_base & 0x00ff_ffff) << 16)
        | (0x89_u64 << 40)
        | (((tss_limit >> 16) & 0xf) << 48)
        | (((tss_base >> 24) & 0xff) << 56);

    unsafe {
        (*gdt).0 = [
            0,
            0x00af_9a00_0000_ffff,
            0x00af_9200_0000_ffff,
            0x00cf_f200_0000_ffff,
            0x00af_fa00_0000_ffff,
            tss_low,
            tss_base >> 32,
        ];
    }

    let pointer = DescriptorTablePointer {
        limit: (size_of::<Gdt>() - 1) as u16,
        base: gdt as u64,
    };

    unsafe {
        asm!(
            "lgdt [{}]",
            "mov ax, {kernel_data}",
            "mov ds, ax",
            "mov es, ax",
            "mov ss, ax",
            "push {kernel_code}",
            "lea rax, [rip + 2f]",
            "push rax",
            "retfq",
            "2:",
            "mov ax, {tss_selector}",
            "ltr ax",
            in(reg) &pointer,
            kernel_data = const KERNEL_DATA,
            kernel_code = const KERNEL_CODE,
            tss_selector = const TSS_SELECTOR,
            out("rax") _,
        );
    }
}

const _: () = assert!(size_of::<TaskStateSegment>() == 104);
