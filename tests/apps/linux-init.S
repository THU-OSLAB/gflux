/* SPDX-License-Identifier: GPL-2.0 */
/* A real ELF init for the guest boot test. This intentionally uses the Linux
 * application ABI: loading it is not evidence that application entry works.
 * The marker and C regressions require actual application execution; pause
 * then keeps PID 1 alive without consuming a worker core.
 */
#define SYS_WRITE 1
#define SYS_PAUSE 34
#define SYS_RT_SIGRETURN 15
#define SYS_GETPID 39
#define SYS_KILL 62
#define SIGUSR1 10
#define STDOUT_FILENO 1
#define RFLAGS_DF 0x400
#define CPUID_OSPKE (1 << 4)

.section .text
.global _start
_start:
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    test $CPUID_OSPKE, %ecx
    jz .Linitial_domain_recorded
    xor %ecx, %ecx
    rdpkru
    mov %eax, gflux_init_entry_pkru(%rip)
.Linitial_domain_recorded:
    mov $SYS_WRITE, %eax
    mov $STDOUT_FILENO, %edi
    lea init_message(%rip), %rsi
    mov $init_message_end-init_message, %edx
    syscall
    call gflux_init_tests
.Linit_wait:
    mov $SYS_PAUSE, %eax
    syscall
    jmp .Linit_wait

/* These remain ordinary Linux syscall instructions in the input ELF. */
.global gflux_init_sigreturn
gflux_init_sigreturn:
    mov $SYS_RT_SIGRETURN, %rax
    syscall
    ud2

.global gflux_init_redzone_probe
gflux_init_redzone_probe:
    movabs $0x123456789abcdef0, %rdx
    mov %rdx, -8(%rsp)
    mov $SYS_GETPID, %eax
    syscall
    cmp %rdx, -8(%rsp)
    jne .Linit_redzone_failed
    ret
.Linit_redzone_failed:
    mov $-1, %rax
    ret

.global gflux_init_signal_probe
gflux_init_signal_probe:
    movabs $0x13579bdf2468ace0, %rdx
    movq %rdx, %xmm0
    mov $SYS_KILL, %eax
    mov $SIGUSR1, %esi
    syscall
    movq %xmm0, %rcx
    cmp %rdx, %rcx
    jne .Linit_signal_failed
    ret
.Linit_signal_failed:
    mov $-1, %rax
    ret

.global gflux_init_df_probe
gflux_init_df_probe:
    mov $SYS_WRITE, %eax
    mov $STDOUT_FILENO, %edi
    lea .Ldf_message(%rip), %rsi
    mov $.Ldf_message_end-.Ldf_message, %edx
    std
    syscall
    pushfq
    pop %rcx
    cld
    test $RFLAGS_DF, %ecx
    jz .Ldf_failed
    cmp $.Ldf_message_end-.Ldf_message, %rax
    jne .Ldf_failed
    xor %eax, %eax
    ret
.Ldf_failed:
    mov $-1, %rax
    ret

.global gflux_init_step_probe
gflux_init_step_probe:
    mov $SYS_KILL, %eax
    mov $12, %esi
    syscall
    ud2 /* SIGUSR2 redirects its return to the following cold load. */
.global gflux_init_step_target
gflux_init_step_target:
    movq (%rdi), %rax
.global gflux_init_step_after
gflux_init_step_after:
    ud2 /* A TF trap must precede this instruction. */
.global gflux_init_step_done
gflux_init_step_done:
    xor %eax, %eax
    ret

.section .rodata
.Ldf_message:
    .ascii "[gflux-init] DF copy probe\n"
.Ldf_message_end:
init_message:
    .ascii "[gflux-init] application entry reached\n"
init_message_end:
.section .note.GNU-stack,"",@progbits
