.section .text, "ax"
.code64

.set KERNEL_CODE_SELECTOR, 0x08
.set KERNEL_DATA_SELECTOR, 0x10
.set TSS_SELECTOR,         0x28

.global gflux_load_gdt
.type gflux_load_gdt, @function
gflux_load_gdt:
    lgdt (%rdi)
    movw $KERNEL_DATA_SELECTOR, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    /* A far return reloads CS from the new per-host_cpu GDT. */
    pushq $KERNEL_CODE_SELECTOR
    leaq .Lgdt_code_segment_reloaded(%rip), %rax
    pushq %rax
    lretq
.Lgdt_code_segment_reloaded:
    movw $TSS_SELECTOR, %ax
    ltr %ax
    ret
.size gflux_load_gdt, . - gflux_load_gdt

.section .note.GNU-stack,"",@progbits

