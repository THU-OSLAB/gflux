.section .text, "ax"
.code64

.global gflux_page_fault_entry
.type gflux_page_fault_entry, @function
gflux_page_fault_entry:
    cli
    movq %cr2, %rdi
    movq 0(%rsp), %rsi
    movq 8(%rsp), %rdx
    andq $-16, %rsp
    call gflux_page_fault
1:
    hlt
    jmp 1b
.size gflux_page_fault_entry, . - gflux_page_fault_entry

.section .note.GNU-stack,"",@progbits
