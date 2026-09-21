.section .text, "ax"
.code64

.set STACK_ALIGNMENT,         16
.set TLB_SHOOTDOWN_VECTOR,    0xef
.set SIDECAR_TIMER_VECTOR,    0xf0
.set NOTIFY_VECTOR,          0xf1
.set NOTIFY_RETURN_VECTOR,   0xf2
.set FAULT_RETURN_VECTOR,    0xf3
.set FAULT_SUCCESS_VECTOR,   0xf4
.set REGISTER_HANDLERS_VECTOR, 0xf5
.set MPK_APP_READY_VECTOR,     0xf6
.set SIDECAR_REQUEST_VECTOR,   0xf7
.set NOTIFY_POLL_VECTOR,       0xf8
.set NOTIFY_SEND_VECTOR,       0xf9
.set SERVICE_VECTOR,           0xfa
.set SPURIOUS_VECTOR,        0xff

.global gflux_page_fault_entry
.type gflux_page_fault_entry, @function
gflux_page_fault_entry:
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
    testb $3, 136(%rsp)
    jz .Lpage_fault_kernel_gs
    swapgs
.Lpage_fault_kernel_gs:
    movq %rsp, %r12
    movq %cr2, %rdi
    movq %rsp, %rsi
    andq $-STACK_ALIGNMENT, %rsp
    call gflux_page_fault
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
    addq $8, %rsp
    testb $3, 8(%rsp)
    jz .Lpage_fault_iret
    swapgs
.Lpage_fault_iret:
    iretq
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
    testb $3, 128(%rsp)
    jz .Lkernel_gs_\@
    swapgs
.Lkernel_gs_\@:
    movq %rsp, %r12
    movl $\vector, %edi
    movq %rsp, %rsi
    andq $-STACK_ALIGNMENT, %rsp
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
    testb $3, 8(%rsp)
    jz .Liret_\@
    swapgs
.Liret_\@:
    iretq
.size \name, . - \name
.endm

GFLUX_INTERRUPT_ENTRY gflux_sidecar_timer_entry, SIDECAR_TIMER_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_tlb_shootdown_entry, TLB_SHOOTDOWN_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_notify_vector_entry, NOTIFY_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_fast_return_entry, NOTIFY_RETURN_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_fault_return_entry, FAULT_RETURN_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_fault_success_entry, FAULT_SUCCESS_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_register_handlers_entry, REGISTER_HANDLERS_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_mpk_app_ready_entry, MPK_APP_READY_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_sidecar_request_entry, SIDECAR_REQUEST_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_notify_poll_entry, NOTIFY_POLL_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_notify_send_entry, NOTIFY_SEND_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_service_entry, SERVICE_VECTOR
GFLUX_INTERRUPT_ENTRY gflux_spurious_vector_entry, SPURIOUS_VECTOR

.section .note.GNU-stack,"",@progbits
