.text
.p2align 4
/* A standard SA_SIGINFO entry has three arguments. Linux restores the
 * interrupted registers after the handler returns through its restorer.
 * Look up the calling kernel TID before running host code that needs TLS.
 */
.p2align 4
.globl gflux_signal_posix
.type gflux_signal_posix,@function
gflux_signal_posix:
    pushq %rdi
    pushq %rsi
    pushq %rdx
    movl $186, %eax /* __NR_gettid */
    syscall
    movl %eax, %edi
    call gflux_posix_identity
    movq %rdx, %rcx /* logical CPU */
    popq %rdx
    popq %rsi
    popq %rdi
    testq %rax, %rax
    jz .Linvalid_signal_metadata
    pushq %r12
    rdfsbase %r12
    wrfsbase %rax
    call gflux_dispatch_posix_signal
    wrfsbase %r12
    popq %r12
    ret
.Linvalid_signal_metadata:
    addl $128, %edi
    movl $231, %eax
    syscall
.size gflux_signal_posix,.-gflux_signal_posix
.section .note.GNU-stack,"",@progbits
