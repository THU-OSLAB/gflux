.section .text, "ax"
.code64

.global gflux_page_fault_entry
.type gflux_page_fault_entry, @function
gflux_page_fault_entry:
    cli
    movq %cr2, %rdi
    movq 0(%rsp), %rsi
    movq 8(%rsp), %rdx
    andq $-16, %rsp
    call gflux_page_fault
1:
    hlt
    jmp 1b
.size gflux_page_fault_entry, . - gflux_page_fault_entry

.macro GFLUX_INTERRUPT_ENTRY name, vector
.global \name
.type \name, @function
\name:
    cld
    pushq %rax
    pushq %rcx
    pushq %rdx
    pushq %rbx
    pushq %rbp
    pushq %rsi
    pushq %rdi
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, %r12
    movl $\vector, %edi
    movq %rsp, %rsi
    andq $-16, %rsp
    call gflux_interrupt
    movq %r12, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rdi
    popq %rsi
    popq %rbp
    popq %rbx
    popq %rdx
    popq %rcx
    popq %rax
    iretq
.size \name, . - \name
.endm

GFLUX_INTERRUPT_ENTRY gflux_notify_vector_entry, 0xf1
GFLUX_INTERRUPT_ENTRY gflux_fast_return_entry, 0xf2
GFLUX_INTERRUPT_ENTRY gflux_spurious_vector_entry, 0xff

.section .note.GNU-stack,"",@progbits
