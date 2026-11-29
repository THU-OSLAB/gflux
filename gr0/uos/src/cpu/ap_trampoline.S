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
.set IA32_EFER,                 0xc0000080
.set EFER_LONG_MODE_ENABLE,     (1 << 8)
.set EFER_NO_EXECUTE_ENABLE,    (1 << 11)
.set CR0_PROTECTED_MODE,        (1 << 0)
.set CR0_PAGING,                (1 << 31)
.set CR4_PHYSICAL_ADDRESS_EXT,  (1 << 5)
.set KERNEL_CODE64_SELECTOR,    0x08
.set KERNEL_DATA64_SELECTOR,    0x10
.set KERNEL_CODE32_SELECTOR,    0x18
.set KERNEL_DATA32_SELECTOR,    0x20
.set GDT_NULL,                  0x0000000000000000
.set GDT_KERNEL_CODE64,         0x00af9a000000ffff
.set GDT_KERNEL_DATA64,         0x00af92000000ffff
.set GDT_KERNEL_CODE32,         0x00cf9a000000ffff
.set GDT_KERNEL_DATA32,         0x00cf92000000ffff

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
    orl $CR0_PROTECTED_MODE, %eax
    movl %eax, %cr0
    ljmpl *AP_PM_JUMP_PA

.code32
ap_protected:
    movw $KERNEL_DATA32_SELECTOR, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss

    movl AP_CR3_PA, %eax
    movl %eax, %cr3
    movl %cr4, %eax
    orl $CR4_PHYSICAL_ADDRESS_EXT, %eax
    movl %eax, %cr4

    movl $IA32_EFER, %ecx
    rdmsr
    orl $(EFER_LONG_MODE_ENABLE | EFER_NO_EXECUTE_ENABLE), %eax
    wrmsr

    movl %cr0, %eax
    orl $CR0_PAGING, %eax
    movl %eax, %cr0
    ljmpl *AP_LM_JUMP_PA

.code64
ap_long:
    movw $KERNEL_DATA64_SELECTOR, %ax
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
.Lap_unexpected_return:
    cli
    hlt
    jmp .Lap_unexpected_return

.align 8
ap_gdt:
    .quad GDT_NULL
    .quad GDT_KERNEL_CODE64
    .quad GDT_KERNEL_DATA64
    .quad GDT_KERNEL_CODE32
    .quad GDT_KERNEL_DATA32
ap_gdt_end:
ap_gdt_ptr:
    .word ap_gdt_end - ap_gdt - 1
    .long AP_GDT_PA
ap_pm_jump:
    .long AP_PROTECTED_PA
    .word KERNEL_CODE32_SELECTOR
ap_lm_jump:
    .long AP_LONG_PA
    .word KERNEL_CODE64_SELECTOR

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
