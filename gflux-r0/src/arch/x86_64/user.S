.section .user_text, "ax"
.code64

.global gflux_enter_user
.type gflux_enter_user, @function
gflux_enter_user:
    movw $0x1b, %ax
    movw %ax, %ds
    movw %ax, %es
    pushq $0x1b
    pushq %rsi
    pushq $0x202
    pushq $0x23
    pushq %rdi
    iretq
.size gflux_enter_user, . - gflux_enter_user

.global gflux_user_idle
.type gflux_user_idle, @function
gflux_user_idle:
1:
    pause
    jmp 1b
.size gflux_user_idle, . - gflux_user_idle

.global gflux_user_notify_handler
.type gflux_user_notify_handler, @function
gflux_user_notify_handler:
    int $0xf2
    ud2
.size gflux_user_notify_handler, . - gflux_user_notify_handler

.section .note.GNU-stack,"",@progbits
