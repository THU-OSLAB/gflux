.section .ap_trampoline, "ax"
.code16

.set AP_TRAMPOLINE_PA, 0x8000
.set AP_PROTECTED_PA, AP_TRAMPOLINE_PA + ap_protected - ap_trampoline_start
.set AP_LONG_PA, AP_TRAMPOLINE_PA + ap_long - ap_trampoline_start
.set AP_GDT_PA, AP_TRAMPOLINE_PA + ap_gdt - ap_trampoline_start
.set AP_GDT_PTR_PA, AP_TRAMPOLINE_PA + ap_gdt_ptr - ap_trampoline_start
.set AP_PM_JUMP_PA, AP_TRAMPOLINE_PA + ap_pm_jump - ap_trampoline_start
.set AP_LM_JUMP_PA, AP_TRAMPOLINE_PA + ap_lm_jump - ap_trampoline_start
.set AP_CR3_PA, AP_TRAMPOLINE_PA + ap_boot_cr3 - ap_trampoline_start
.set AP_STACK_PA, AP_TRAMPOLINE_PA + ap_boot_stack - ap_trampoline_start
.set AP_ENTRY_PA, AP_TRAMPOLINE_PA + ap_boot_entry - ap_trampoline_start
.set AP_ID_PA, AP_TRAMPOLINE_PA + ap_boot_id - ap_trampoline_start

.global ap_trampoline_start
.global ap_trampoline_end
.global ap_boot_cr3
.global ap_boot_stack
.global ap_boot_entry
.global ap_boot_id
.type ap_trampoline_start, @object
ap_trampoline_start:
    cli
    cld
    xorw %ax, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    lgdt AP_GDT_PTR_PA

    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl *AP_PM_JUMP_PA

.code32
ap_protected:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    movl AP_CR3_PA, %eax
    movl %eax, %cr3
    movl %cr4, %eax
    orl $(1 << 5), %eax
    movl %eax, %cr4

    movl $0xc0000080, %ecx
    rdmsr
    orl $(1 << 8), %eax
    wrmsr

    movl %cr0, %eax
    orl $(1 << 31), %eax
    movl %eax, %cr0
    ljmpl *AP_LM_JUMP_PA

.code64
ap_long:
    movw $0x20, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    xorw %ax, %ax
    movw %ax, %fs
    movw %ax, %gs

    movabsq $AP_STACK_PA, %rax
    movq (%rax), %rsp
    xorq %rbp, %rbp
    movabsq $AP_ID_PA, %rax
    movl (%rax), %edi
    movabsq $AP_ENTRY_PA, %rax
    call *(%rax)
1:
    cli
    hlt
    jmp 1b

.align 8
ap_gdt:
    .quad 0x0000000000000000
    .quad 0x00cf9a000000ffff
    .quad 0x00cf92000000ffff
    .quad 0x00af9a000000ffff
    .quad 0x00af92000000ffff
ap_gdt_end:
ap_gdt_ptr:
    .word ap_gdt_end - ap_gdt - 1
    .long AP_GDT_PA
ap_pm_jump:
    .long AP_PROTECTED_PA
    .word 0x08
ap_lm_jump:
    .long AP_LONG_PA
    .word 0x18

.align 8
ap_boot_cr3:
    .quad 0
ap_boot_stack:
    .quad 0
ap_boot_entry:
    .quad 0
ap_boot_id:
    .long 0

ap_trampoline_end:
.size ap_trampoline_start, . - ap_trampoline_start

.section .note.GNU-stack,"",@progbits

