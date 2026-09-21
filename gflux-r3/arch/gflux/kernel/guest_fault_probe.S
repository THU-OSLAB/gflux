/* SPDX-License-Identifier: GPL-2.0 */
#include <linux/linkage.h>

#define PROBE_FRAME_BYTES 32
#define PROBE_OLD_MXCSR 16
#define PROBE_NEW_MXCSR 20
#define PROBE_FSBASE 0x300000006000
#define PROBE_READ_MXCSR 0x5f80
#define PROBE_WRITE_MXCSR 0x3f80
#define RESULT_VALUE 0
#define RESULT_FSBASE 8
#define RESULT_XMM 16
#define RESULT_MXCSR 24
#define RESULT_FLAGS 32
#define RESULT_GPRS 40
#define REQUIRED_FLAGS 0x441 /* CF, ZF, DF; MOV does not change them. */

/* RDI=user address, RSI=result, RDX=SIMD/store tag, ECX=write first.
 * Preserve the caller's FS/SSE state. The fault itself must preserve every
 * live value below while another Linux task runs on this same pinned CPU.
 */
.section .text, "ax"
SYM_FUNC_START(gflux_guest_fault_probe)
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    subq $PROBE_FRAME_BYTES, %rsp
    movdqu %xmm0, (%rsp)
    stmxcsr PROBE_OLD_MXCSR(%rsp)
    movq %rsi, %rbx
    movq %rdx, %r13
    rdfsbase %r12
    movabsq $PROBE_FSBASE, %r14
    wrfsbase %r14
    movq %r13, %xmm0
    movabsq $0x1122334455667788, %r8
    movabsq $0x2233445566778899, %r9
    movabsq $0x33445566778899aa, %r10
    movabsq $0x445566778899aabb, %r11
    movabsq $0x5566778899aabbcc, %r15
    testl %ecx, %ecx
    jnz .Lguest_probe_arm_write
    movl $PROBE_READ_MXCSR, PROBE_NEW_MXCSR(%rsp)
    ldmxcsr PROBE_NEW_MXCSR(%rsp)
    xorl %eax, %eax
    stc
    std
.Lguest_probe_read:
    movq (%rdi), %rax
    jmp .Lguest_probe_record
.Lguest_probe_arm_write:
    movl $PROBE_WRITE_MXCSR, PROBE_NEW_MXCSR(%rsp)
    ldmxcsr PROBE_NEW_MXCSR(%rsp)
    xorl %eax, %eax
    stc
    std
    movq %rdx, (%rdi)
    movq (%rdi), %rax
.Lguest_probe_record:
    movq %rax, RESULT_VALUE(%rbx)
    pushfq
    popq %rax
    movq %rax, RESULT_FLAGS(%rbx)
    cld
    rdfsbase %rax
    movq %rax, RESULT_FSBASE(%rbx)
    movq %xmm0, %rax
    movq %rax, RESULT_XMM(%rbx)
    stmxcsr RESULT_MXCSR(%rbx)
    xorl %eax, %eax
    movq $0, RESULT_GPRS(%rbx)
    movabsq $0x1122334455667788, %rdx
    cmpq %rdx, %r8
    jne .Lguest_probe_bad_gprs
    movabsq $0x2233445566778899, %rdx
    cmpq %rdx, %r9
    jne .Lguest_probe_bad_gprs
    movabsq $0x33445566778899aa, %rdx
    cmpq %rdx, %r10
    jne .Lguest_probe_bad_gprs
    movabsq $0x445566778899aabb, %rdx
    cmpq %rdx, %r11
    jne .Lguest_probe_bad_gprs
    movabsq $0x5566778899aabbcc, %rdx
    cmpq %rdx, %r15
    jne .Lguest_probe_bad_gprs
    jmp .Lguest_probe_restore
.Lguest_probe_bad_gprs:
    movq $1, RESULT_GPRS(%rbx)
.Lguest_probe_restore:
    wrfsbase %r12
    movdqu (%rsp), %xmm0
    ldmxcsr PROBE_OLD_MXCSR(%rsp)
    addq $PROBE_FRAME_BYTES, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    ret
SYM_FUNC_END(gflux_guest_fault_probe)
.section .note.GNU-stack,"",@progbits
