.section .multiboot, "a"
.align 4
.set MULTIBOOT_MAGIC,    0x1badb002
.set MULTIBOOT_FLAGS,    0x00000003
.set MULTIBOOT_CHECKSUM, -(MULTIBOOT_MAGIC + MULTIBOOT_FLAGS)
.long MULTIBOOT_MAGIC
.long MULTIBOOT_FLAGS
.long MULTIBOOT_CHECKSUM

.section .boot, "ax"
.code32
.global _start
.type _start, @function
_start:
    cli
    movl $boot_stack_top, %esp
    movl %eax, boot_magic
    movl %ebx, boot_info

    /* Identity-map the first GiB with 2 MiB pages. */
    movl $pd_table, %edi
    xorl %ecx, %ecx
1:
    movl %ecx, %eax
    shll $21, %eax
    orl $0x083, %eax
    cmpl $1, %ecx
    jb 4f
    cmpl $3, %ecx
    jae 4f
    orl $0x004, %eax          /* only 2-6 MiB is user accessible */
4:
    movl %eax, (%edi, %ecx, 8)
    movl $0, 4(%edi, %ecx, 8)
    incl %ecx
    cmpl $512, %ecx
    jne 1b

    movl $pd_table, %eax
    orl $0x007, %eax
    movl %eax, pdpt_table
    movl $0, pdpt_table + 4

    /* Map the MMIO window uncached; it contains xAPIC at 0xfee00000. */
    movl $pd_high_table, %edi
    xorl %ecx, %ecx
3:
    movl %ecx, %eax
    shll $21, %eax
    addl $0xc0000000, %eax
    orl $0x093, %eax          /* present | writable | PCD | 2 MiB */
    movl %eax, (%edi, %ecx, 8)
    movl $0, 4(%edi, %ecx, 8)
    incl %ecx
    cmpl $512, %ecx
    jne 3b

    movl $pd_high_table, %eax
    orl $0x007, %eax
    movl %eax, pdpt_table + 24
    movl $0, pdpt_table + 28

    movl $pdpt_table, %eax
    orl $0x007, %eax
    movl %eax, pml4_table
    movl $0, pml4_table + 4

    movl $pml4_table, %eax
    movl %eax, %cr3

    movl %cr4, %eax
    orl $(1 << 5), %eax       /* CR4.PAE */
    movl %eax, %cr4

    movl $0xc0000080, %ecx    /* IA32_EFER */
    rdmsr
    orl $(1 << 8), %eax       /* EFER.LME */
    wrmsr

    movl %cr0, %eax
    orl $(1 << 31), %eax      /* CR0.PG */
    movl %eax, %cr0

    lgdt gdt64_ptr
    ljmp $0x08, $long_mode_start

.code64
long_mode_start:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs

    leaq boot_stack_top(%rip), %rsp
    xorq %rbp, %rbp
    movl boot_magic(%rip), %edi
    movl boot_info(%rip), %esi
    call gflux_main

2:
    cli
    hlt
    jmp 2b

.size _start, . - _start

.align 8
gdt64:
    .quad 0
    .quad 0x00af9a000000ffff
    .quad 0x00af92000000ffff
gdt64_end:
gdt64_ptr:
    .word gdt64_end - gdt64 - 1
    .long gdt64

.section .bss, "aw", @nobits
.align 4
boot_magic:
    .skip 4
boot_info:
    .skip 4

.align 4096
pml4_table:
    .skip 4096
pdpt_table:
    .skip 4096
pd_table:
    .skip 4096
pd_high_table:
    .skip 4096

.align 16
boot_stack_bottom:
    .skip 65536
boot_stack_top:

.section .note.GNU-stack,"",@progbits
