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
/* The device range and its generated entry table share Rust's allocation. */
.set DEVICE_VECTOR_FIRST,    {device_vector}
.set DEVICE_VECTOR_COUNT,    {device_slots}

.set EXCEPTION_CS_OFFSET, (15 * 8 + 8 + 8)
.set DIVIDE_ERROR_VECTOR, 0
.set DEBUG_VECTOR, 1
.set BREAKPOINT_VECTOR, 3
.set OVERFLOW_VECTOR, 4
.set INVALID_OPCODE_VECTOR, 6
.set INVALID_TSS_VECTOR, 10
.set SEGMENT_NOT_PRESENT_VECTOR, 11
.set STACK_FAULT_VECTOR, 12
.set GENERAL_PROTECTION_VECTOR, 13
.set PAGE_FAULT_VECTOR, 14
.set X87_ERROR_VECTOR, 16
.set ALIGNMENT_CHECK_VECTOR, 17
.set SIMD_ERROR_VECTOR, 19
.set NO_HARDWARE_ERROR, 0
.set HAS_HARDWARE_ERROR, 1

.macro GFLUX_EXCEPTION_ENTRY name, vector, has_error
.global \name
.type \name, @function
\name:
    cld
    .if !\has_error
        pushq $0
    .endif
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
    testb $3, EXCEPTION_CS_OFFSET(%rsp)
    jz .Lexception_kernel_gs_\@
    swapgs
.Lexception_kernel_gs_\@:
    movq %rsp, %r12
    movq $\vector, %rdi
    xorl %esi, %esi
    .if \vector == PAGE_FAULT_VECTOR
        movq %cr2, %rsi
    .endif
    movq %rsp, %rdx
    andq $-STACK_ALIGNMENT, %rsp
    call gflux_exception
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
    jz .Lexception_iret_\@
    swapgs
.Lexception_iret_\@:
    iretq
.size \name, . - \name
.endm

GFLUX_EXCEPTION_ENTRY gflux_divide_entry, DIVIDE_ERROR_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_debug_entry, DEBUG_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_breakpoint_entry, BREAKPOINT_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_overflow_entry, OVERFLOW_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_invalid_opcode_entry, INVALID_OPCODE_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_invalid_tss_entry, INVALID_TSS_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_segment_entry, SEGMENT_NOT_PRESENT_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_stack_fault_entry, STACK_FAULT_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_protection_entry, GENERAL_PROTECTION_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_page_fault_entry, PAGE_FAULT_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_math_entry, X87_ERROR_VECTOR, NO_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_alignment_entry, ALIGNMENT_CHECK_VECTOR, HAS_HARDWARE_ERROR
GFLUX_EXCEPTION_ENTRY gflux_simd_entry, SIMD_ERROR_VECTOR, NO_HARDWARE_ERROR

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

.altmacro
.macro GFLUX_DEVICE_ENTRY slot
GFLUX_INTERRUPT_ENTRY gflux_device_irq_\slot, (DEVICE_VECTOR_FIRST + \slot)
.endm
.set device_slot, 0
.rept DEVICE_VECTOR_COUNT
GFLUX_DEVICE_ENTRY %device_slot
.set device_slot, device_slot + 1
.endr
.section .rodata,"a"
.balign 8
.global gflux_device_irq_entries
gflux_device_irq_entries:
.macro GFLUX_DEVICE_ADDRESS slot
    .quad gflux_device_irq_\slot
.endm
.set device_slot, 0
.rept DEVICE_VECTOR_COUNT
GFLUX_DEVICE_ADDRESS %device_slot
.set device_slot, device_slot + 1
.endr
.noaltmacro

.section .note.GNU-stack,"",@progbits
