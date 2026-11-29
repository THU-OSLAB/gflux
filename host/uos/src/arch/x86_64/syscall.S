.section .text, "ax"
.code64

/* SYSCALL leaves CPL3 RSP untouched. Switch to the host-owned per-CPU stack
 * before any push or Rust call. IA32_FMASK has cleared IF/DF/TF/AC.
 */
.global gflux_syscall_entry
.type gflux_syscall_entry, @function
gflux_syscall_entry:
    swapgs
    movq %rsp, %gs:GFLUX_SYSCALL_USER_RSP
    movq %gs:GFLUX_SYSCALL_STACK_TOP, %rsp
    /* Synthetic hardware tail for the existing checked frame contracts. */
    pushq $0x1b
    pushq %gs:GFLUX_SYSCALL_USER_RSP
    pushq %r11
    pushq $0x23
    pushq %rcx
    btq $63, %rax
    jnc .Lraw
    /* A negative or arbitrary high-bit App syscall number is not a host
     * operation. Only the bounded tagged operation namespace is reserved.
     */
    pushq %rax
    btrq $63, %rax
    cmpq ${syscall_max}, %rax
    popq %rax
    jbe .Ltagged
.Lraw:
    pushq $0 /* PageFaultFrame.error */
    jmp .Lsave_raw

.macro SAVE_GPRS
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
.endm

.macro RESTORE_GPRS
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
.endm

.Ltagged:
    SAVE_GPRS
    /* Intel SYSRET faults in CPL0 for a noncanonical RCX. */
    movq 104(%rsp), %r10
    shrq $47, %r10
    jnz .Lbad_return
    cld
    movq %rsp, %rdi
    call gflux_syscall_dispatch
    testb %al, %al
    jnz .Lcontext_return
    RESTORE_GPRS
    movq %gs:GFLUX_SYSCALL_USER_RSP, %rsp
    swapgs
    sysretq

.Lcontext_return:
    RESTORE_GPRS
    swapgs
    iretq

.Lsave_raw:
    SAVE_GPRS
    subq $2, 128(%rsp) /* context RIP names the application SYSCALL itself */
    cld
    movq %rsp, %r12
    movq $0x100, %rdi /* synthetic GFLUX_TRAP_SYSCALL */
    xorl %esi, %esi
    movq %rsp, %rdx
    andq $-16, %rsp
    call gflux_exception
    movq %r12, %rsp
    RESTORE_GPRS
    addq $8, %rsp
    swapgs
    iretq

.Lbad_return:
    call gflux_syscall_bad_return
    ud2
.size gflux_syscall_entry, . - gflux_syscall_entry

.section .note.GNU-stack,"",@progbits
