/* SPDX-License-Identifier: GPL-2.0 */
/* SYSCALL does not load TSS.RSP0. Never push or call on the CPL3 stack. */
.section .text, "ax"
.code64
.global gflux_switcher_syscall
.type gflux_switcher_syscall, @function
gflux_switcher_syscall:
    swapgs
    lfence
    movq %rsp, %gs:GFLUX_SYSCALL_USER_RSP
    movq %gs:GFLUX_SYSCALL_STACK_TOP, %rsp

    /* InterruptFrame, with no error slot: 20 words keep RSP aligned for C. */
    pushq ${user_ds}
    pushq %gs:GFLUX_SYSCALL_USER_RSP
    pushq %r11
    pushq ${user_cs}
    pushq %rcx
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
    cld
    movq %rsp, %rdi
    call gflux_switcher_syscall_dispatch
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
    /* The dispatcher leaves only a sanitized CPL3 frame on the host stack. */
    swapgs
    iretq
.size gflux_switcher_syscall, . - gflux_switcher_syscall
.section .note.GNU-stack,"",@progbits
