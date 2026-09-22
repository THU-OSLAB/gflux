/* SPDX-License-Identifier: GPL-2.0 */
/* Observe the initial domain before libc startup or any application syscall.
 * Preserve the standard ELF entry registers and stack for the real CRT.
 */
#define CPUID_OSPKE (1 << 4)
.section .text
.global gflux_libc_start
.type gflux_libc_start, @function
gflux_libc_start:
    push %rax
    push %rbx
    push %rcx
    push %rdx
    mov $7, %eax
    xor %ecx, %ecx
    cpuid
    test $CPUID_OSPKE, %ecx
    jz .Llibc_domain_recorded
    xor %ecx, %ecx
    rdpkru
    mov %eax, gflux_libc_entry_pkru(%rip)
.Llibc_domain_recorded:
    pop %rdx
    pop %rcx
    pop %rbx
    pop %rax
    jmp _start
.size gflux_libc_start, . - gflux_libc_start
.section .note.GNU-stack,"",@progbits
