.section .user_text, "ax"
.code64

.set USER_DATA_SELECTOR,        0x1b
.set USER_CODE_SELECTOR,        0x23
.set USER_INITIAL_RFLAGS,       0x202
.set HUGE_PAGE_SHIFT,           21
.set PAGE_SHIFT,                12
.set DELEGATED_FAULT_BASE,      0x800000
.set FAULTS_PER_WORKER,         32
.set NOTIFY_RETURN_VECTOR,      0xf2
.set FAULT_RETURN_VECTOR,       0xf3
.set FAULT_SUCCESS_VECTOR,      0xf4
.set MPK_APP_READY_VECTOR,      0xf6
.set SIDECAR_REQUEST_VECTOR,    0xf7
.set CONTROL_WORKER_READY,      1
.set CONTROL_TLB_POLL_TEST,     2
.set DIRECT_BENCH_VECTOR,       6
.set BRINGUP_GFLUX_ID,          1
.set CONTROL_START_OFFSET,      0
.set CONTROL_CPU_ID_OFFSET,     8
.set CONTROL_MPK_ENABLED_OFFSET, 16
.set CONTROL_NOTIFY_HOLD_OFFSET, 24
.set CONTROL_NOTIFY_ENTERED_OFFSET, 32
.set CONTROL_NOTIFY_STATE_OFFSET, 40
.set CONTROL_IRQ_PROBE_OFFSET,    48
.set CONTROL_HANDLER_STACK_OFFSET, 72
.set CONTROL_SEND_PROBE_OFFSET,    80
.set CONTROL_NOTIFY_LAST_VECTOR_OFFSET, 112
.set CONTROL_TLB_PROBE_ARM_OFFSET, 120
.set GFLUX_REG_UIRRV_OFFSET,     128
.set GFLUX_PROBE_CONTROL_OFFSET, (GFLUX_REG_UIRRV_OFFSET + 32)
.set GFLUX_APP_PKRU,         0xffffffe3

/* Only this privilege-changing stub executes at CPL0. Keep it in the r0
 * high-half text rather than exposing privileged entry code in the payload.
 */
.pushsection .text, "ax"
.global gflux_enter_user
.type gflux_enter_user, @function
gflux_enter_user:
    movq %rdi, %r8
    movq %rdx, %rdi
    movw $USER_DATA_SELECTOR, %ax
    movw %ax, %ds
    movw %ax, %es
    pushq $USER_DATA_SELECTOR
    pushq %rsi
    pushq $USER_INITIAL_RFLAGS
    pushq $USER_CODE_SELECTOR
    pushq %r8
    /* Give CPL3 its GS base; interrupt entry restores the kernel GS base. */
    swapgs
    iretq
.size gflux_enter_user, . - gflux_enter_user
.popsection

.global gflux_user_idle
.type gflux_user_idle, @function
gflux_user_idle:
    movq %rdi, %rbx
    leaq gflux_probe_notification_entry(%rip), %rdi
    leaq gflux_user_fault_handler(%rip), %rsi
    movq CONTROL_HANDLER_STACK_OFFSET(%rbx), %rdx
    xorq %r10, %r10 /* Bootstrap notification storage is R0-owned. */
    movq ${cpu_register}, %rax
    btsq $63, %rax
    syscall
    testq %rax, %rax
    jz .Lhandlers_registered
    ud2
.Lhandlers_registered:
    movq %rbx, %rdi
.Lwait_for_fault_arm:
    cmpq $0, CONTROL_START_OFFSET(%rdi)
    jne .Lrun_fault_probe
    pause
    jmp .Lwait_for_fault_arm
.Lrun_fault_probe:
    movq CONTROL_CPU_ID_OFFSET(%rdi), %r13
    shlq $HUGE_PAGE_SHIFT, %r13
    addq $DELEGATED_FAULT_BASE, %r13
    xorq %r12, %r12
.Lrun_next_fault:
    movq %r12, %rax
    shlq $PAGE_SHIFT, %rax
    addq %r13, %rax
    movq (%rax), %rax
    int $FAULT_SUCCESS_VECTOR
    incq %r12
    cmpq $FAULTS_PER_WORKER, %r12
    jne .Lrun_next_fault
.Lreport_worker_ready:
    /* Run the same inline save/restore helpers used by Linux irqflags.h. */
    movq CONTROL_NOTIFY_STATE_OFFSET(%rbx), %rdi
    leaq CONTROL_IRQ_PROBE_OFFSET(%rbx), %rsi
    leaq CONTROL_NOTIFY_ENTERED_OFFSET(%rbx), %rdx
    call gflux_irq_enable_probe
    movq CONTROL_NOTIFY_STATE_OFFSET(%rbx), %rdi
    leaq CONTROL_SEND_PROBE_OFFSET(%rbx), %rsi
    leaq CONTROL_NOTIFY_ENTERED_OFFSET(%rbx), %rdx
    call gflux_notification_send_probe
    .if {ipi_bench}
    leaq CONTROL_SEND_PROBE_OFFSET(%rbx), %rdi
    call gflux_ipi_bench_probe
    .endif
    movq $CONTROL_WORKER_READY, %rdi
    movq $BRINGUP_GFLUX_ID, %rsi
    int $SIDECAR_REQUEST_VECTOR
.Lwait_for_tlb_probe_arm:
    cmpq $0, CONTROL_TLB_PROBE_ARM_OFFSET(%rbx)
    jne .Lrun_tlb_poll_probe
    pause
    jmp .Lwait_for_tlb_probe_arm
.Lrun_tlb_poll_probe:
    movq $CONTROL_TLB_POLL_TEST, %rdi
    int $SIDECAR_REQUEST_VECTOR
.Lenter_app_mpk_domain:
    cmpq $0, CONTROL_MPK_ENABLED_OFFSET(%rbx)
    je .Lreport_app_mpk_ready
    movl $GFLUX_APP_PKRU, %eax
    xorl %ecx, %ecx
    xorl %edx, %edx
    wrpkru
    cmpl $GFLUX_APP_PKRU, %eax
    jne .Linvalid_app_pkru
.Lreport_app_mpk_ready:
    int $MPK_APP_READY_VECTOR
.Luser_idle:
    pause
    jmp .Luser_idle
.Linvalid_app_pkru:
    ud2
.size gflux_user_idle, . - gflux_user_idle

/* Minimal bring-up dispatcher; the real arch/gflux port dispatches Linux IRQs. */
.global gflux_probe_notification_dispatch
.type gflux_probe_notification_dispatch, @function
gflux_probe_notification_dispatch:
    /* R0 appends the control-page pointer after the four-word return frame.
     * Count real CPL3 entries and let the BSP hold the first handler while it
     * posts more work. RDI remains the saved frame for the return trampoline.
     */
    movq GFLUX_REG_UIRRV_OFFSET(%rdi), %rcx
    .if {ipi_bench}
    cmpq $DIRECT_BENCH_VECTOR, %rcx
    je .Ldirect_ipi_entry
    .endif
    movq GFLUX_PROBE_CONTROL_OFFSET(%rdi), %rax
    movq %rcx, CONTROL_NOTIFY_LAST_VECTOR_OFFSET(%rax)
    lock incq CONTROL_NOTIFY_ENTERED_OFFSET(%rax)
.Lwait_for_notification_release:
    cmpq $0, CONTROL_NOTIFY_HOLD_OFFSET(%rax)
    je .Lnotification_released
    pause
    jmp .Lwait_for_notification_release
.Lnotification_released:
    jmp gflux_probe_return_from_notification
    .if {ipi_bench}
.Ldirect_ipi_entry:
    /* The benchmark handler does not touch Linux or the regular probe count. */
    pushq %rdi
    call gflux_ipi_bench_entry
    popq %rdi
    jmp gflux_probe_return_from_notification
    .endif
.size gflux_probe_notification_dispatch, . - gflux_probe_notification_dispatch

.global gflux_user_fault_handler
.type gflux_user_fault_handler, @function
gflux_user_fault_handler:
    /* r0 supplies a lent PTE address in RDX and the capability-bound leaf in RCX. */
    movq %rcx, (%rdx)
    int $FAULT_RETURN_VECTOR
    ud2
.size gflux_user_fault_handler, . - gflux_user_fault_handler

.section .note.GNU-stack,"",@progbits
