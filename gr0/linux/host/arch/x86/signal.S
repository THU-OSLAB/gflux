.text
.p2align 4
.globl gflux_signal_protected
.type gflux_signal_protected,@function
gflux_signal_protected:
    movq %rdx, %r10
    movq %rcx, %r11
    xorl %ecx, %ecx
    .byte 0x0f, 0x01, 0xee
    testl %eax, %eax
    jne .Linvalid_signal_rights
    movq %r10, %rdx
    movq %r11, %rcx
    jmp .Lhost_signal
.size gflux_signal_protected,.-gflux_signal_protected
.p2align 4
.globl gflux_signal_trusted
.type gflux_signal_trusted,@function
gflux_signal_trusted:
    xorl %ecx, %ecx
.Lhost_signal:
    movq %r8, %r10
    movabsq $0xffffffffffff0000, %r11
    andq %r11, %r10
    movabsq $0x465855494e540000, %r11
    cmpq %r11, %r10
    jne .Linvalid_signal_metadata
    testq %r9, %r9
    jz .Linvalid_signal_metadata
    pushq %r12
    rdfsbase %r12
    wrfsbase %r9
    call gflux_dispatch_host_signal
    wrfsbase %r12
    popq %r12
    ret
.Linvalid_signal_metadata:
    addl $128, %edi
    movq $231, %rax
    syscall
.Linvalid_signal_rights:
    ud2
.size gflux_signal_trusted,.-gflux_signal_trusted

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
.size gflux_signal_posix,.-gflux_signal_posix
.section .note.GNU-stack,"",@progbits
