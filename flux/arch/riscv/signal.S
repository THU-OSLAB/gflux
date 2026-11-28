.text
.option arch, +d
.option norelax
.balign 4
.globl gflux_signal_protected
.type gflux_signal_protected,@function
gflux_signal_protected:
    csrrci a3, 0x000, 1
    csrr t0, 0x040
    j .Lsignal_record
.size gflux_signal_protected,.-gflux_signal_protected
.balign 4
.globl gflux_signal_trusted
.type gflux_signal_trusted,@function
gflux_signal_trusted:
    csrrci a3, 0x000, 1
    mv t0, a4
.Lsignal_record:
    ld tp, 8(t0)
    ld gp, 16(t0)
    addi sp, sp, -16
    sd ra, 8(sp)
    csrr t1, 0x040
    sd t1, 0(sp)
    csrw 0x040, t0
    fscsr zero
    call gflux_dispatch_host_signal
    li t0, 2
    beq a0, t0, .Lsignal_redirected
    ld t0, 0(sp)
    csrw 0x040, t0
.Lsignal_redirected:
    ld ra, 8(sp)
    addi sp, sp, 16
    ret
.size gflux_signal_trusted,.-gflux_signal_trusted
.section .note.GNU-stack,"",@progbits
