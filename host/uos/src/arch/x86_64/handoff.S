/* SPDX-License-Identifier: GPL-2.0 */
/* Parked ring-3 context used from AP online until the Linux handoff IPI. */

.section .user_text, "ax"
.code64

.set USER_DATA_SELECTOR,        0x1b
.set USER_CODE_SELECTOR,        0x23
.set USER_INITIAL_RFLAGS,       0x202
.set NOTIFY_RETURN_VECTOR,      0xf2
.set SIDECAR_REQUEST_VECTOR,    0xf7
.set CONTROL_CPU_READY,      1
.set BRINGUP_GFLUX_ID,          1
.set CONTROL_HANDLER_STACK_OFFSET, 8

/* Only this privilege-changing stub executes at CPL0. Keep it in the host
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
    movq CONTROL_HANDLER_STACK_OFFSET(%rdi), %rsi
    leaq gflux_parked_notification_entry(%rip), %rdi
    movq ${cpu_register}, %rax
    btsq $63, %rax
    syscall
    testq %rax, %rax
    jz .Lhandler_registered
    ud2
.Lhandler_registered:
    /* Report that the parked context is ready for the Linux handoff. */
    movq $CONTROL_CPU_READY, %rdi
    movq $BRINGUP_GFLUX_ID, %rsi
    int $SIDECAR_REQUEST_VECTOR
.Lparked_idle:
    pause
    jmp .Lparked_idle
.size gflux_user_idle, . - gflux_user_idle

.global gflux_parked_notification_entry
.type gflux_parked_notification_entry, @function
gflux_parked_notification_entry:
    /* host saved the interrupted context and set RSP to the synthetic IRQ tail.
     * The parked context has no work before the handoff, so commit the return.
     */
    int $NOTIFY_RETURN_VECTOR
    ud2
.size gflux_parked_notification_entry, . - gflux_parked_notification_entry

.section .note.GNU-stack,"",@progbits
