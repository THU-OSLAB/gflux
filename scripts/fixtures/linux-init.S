/* SPDX-License-Identifier: GPL-2.0 */
/* A real ELF init for the guest boot test. This intentionally uses the Linux
 * application ABI: loading it is not evidence that application entry works.
 * Once syscall rewriting and application return are connected, the marker
 * proves execution; pause keeps PID 1 alive without consuming a worker core.
 */
#define SYS_WRITE 1
#define SYS_PAUSE 34
#define STDOUT_FILENO 1

.section .text
.global _start
_start:
    mov $SYS_WRITE, %eax
    mov $STDOUT_FILENO, %edi
    lea init_message(%rip), %rsi
    mov $init_message_end-init_message, %edx
    syscall
.Linit_wait:
    mov $SYS_PAUSE, %eax
    syscall
    jmp .Linit_wait

.section .rodata
init_message:
    .ascii "[gflux-init] application entry reached\n"
init_message_end:
.section .note.GNU-stack,"",@progbits
