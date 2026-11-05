.text
.p2align 4
.globl gflux_enter_kernel
.type gflux_enter_kernel,@function
gflux_enter_kernel:
    movq %rbx, 0(%rdi)
    movq %rbp, 8(%rdi)
    movq %r12, 16(%rdi)
    movq %r13, 24(%rdi)
    movq %r14, 32(%rdi)
    movq %r15, 40(%rdi)
    movq %rsp, 48(%rdi)
    movq %rdi, %r12
    movq %rsi, %rax
    movq %rdx, %rdi
    subq $8, %rsp
    call *%rax
    movq %r12, %rdi
    jmp .Lrestore_host
.size gflux_enter_kernel,.-gflux_enter_kernel

.p2align 4
.globl gflux_leave_kernel
.type gflux_leave_kernel,@function
gflux_leave_kernel:
.Lrestore_host:
    movq 64(%rdi), %r11
    testq %r11, %r11
    jz .Lhost_tls_ready
    wrfsbase %r11
.Lhost_tls_ready:
    movq 0(%rdi), %rbx
    movq 8(%rdi), %rbp
    movq 16(%rdi), %r12
    movq 24(%rdi), %r13
    movq 32(%rdi), %r14
    movq 40(%rdi), %r15
    movq 48(%rdi), %rsp
    ret
.size gflux_leave_kernel,.-gflux_leave_kernel
.section .note.GNU-stack,"",@progbits
