/* Test-only ring0 receiver. No dispatcher, SWAPGS, PKRU or FPU operations.
 * Only the selected parked R0 worker may receive this dedicated vector.
 * Preserve every clobbered register; IRETQ restores the interrupted flags.
 */
.section .text, "ax"
.global gflux_raw_ipi_entry
.type gflux_raw_ipi_entry, @function
gflux_raw_ipi_entry:
    pushq %rax
    pushq %rcx
    pushq %rdx
    lfence
    rdtsc
    lfence
    shlq $32, %rdx
    orq %rdx, %rax
    movq %rax, GFLUX_RAW_RECEIVER + {entry}(%rip)
    testb $3, 32(%rsp)
    jnz .Lraw_bad_cpl
    movl $0x80b, %ecx /* x2APIC EOI */
    xorl %eax, %eax
    xorl %edx, %edx
    wrmsr
    lfence
    rdtsc
    lfence
    shlq $32, %rdx
    orq %rdx, %rax
    movq %rax, GFLUX_RAW_RECEIVER + {exit}(%rip)
    incq GFLUX_RAW_RECEIVER + {count}(%rip)
    popq %rdx
    popq %rcx
    popq %rax
    iretq
.Lraw_bad_cpl:
    ud2
.size gflux_raw_ipi_entry, . - gflux_raw_ipi_entry
