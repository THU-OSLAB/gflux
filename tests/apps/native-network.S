.section .text
.global _start
_start:
    xor %ebp, %ebp
    and $-16, %rsp
    call main
    ud2
.section .note.GNU-stack,"",@progbits
