.text
.option arch, +d
.option norelax
.balign 4
.globl gflux_enter_kernel
.type gflux_enter_kernel,@function
gflux_enter_kernel:
    sd s0, 0(a0)
    sd s1, 8(a0)
    sd s2, 16(a0)
    sd s3, 24(a0)
    sd s4, 32(a0)
    sd s5, 40(a0)
    sd s6, 48(a0)
    sd s7, 56(a0)
    sd s8, 64(a0)
    sd s9, 72(a0)
    sd s10, 80(a0)
    sd s11, 88(a0)
    sd sp, 96(a0)
    sd ra, 104(a0)
    sd gp, 112(a0)
    sd tp, 120(a0)
    fsd fs0, 128(a0)
    fsd fs1, 136(a0)
    fsd fs2, 144(a0)
    fsd fs3, 152(a0)
    fsd fs4, 160(a0)
    fsd fs5, 168(a0)
    fsd fs6, 176(a0)
    fsd fs7, 184(a0)
    fsd fs8, 192(a0)
    fsd fs9, 200(a0)
    fsd fs10, 208(a0)
    fsd fs11, 216(a0)
    frcsr t0
    sd t0, 224(a0)
    mv s0, a0
    mv t0, a1
    mv a0, a2
    addi sp, sp, -16
    jalr ra, t0, 0
    mv a0, s0
    j gflux_leave_kernel
.size gflux_enter_kernel,.-gflux_enter_kernel

.balign 4
.globl gflux_leave_kernel
.type gflux_leave_kernel,@function
gflux_leave_kernel:
    ld t0, 224(a0)
    fscsr t0
    fld fs0, 128(a0)
    fld fs1, 136(a0)
    fld fs2, 144(a0)
    fld fs3, 152(a0)
    fld fs4, 160(a0)
    fld fs5, 168(a0)
    fld fs6, 176(a0)
    fld fs7, 184(a0)
    fld fs8, 192(a0)
    fld fs9, 200(a0)
    fld fs10, 208(a0)
    fld fs11, 216(a0)
    ld sp, 96(a0)
    ld ra, 104(a0)
    ld gp, 112(a0)
    ld tp, 120(a0)
    ld s0, 0(a0)
    ld s1, 8(a0)
    ld s2, 16(a0)
    ld s3, 24(a0)
    ld s4, 32(a0)
    ld s5, 40(a0)
    ld s6, 48(a0)
    ld s7, 56(a0)
    ld s8, 64(a0)
    ld s9, 72(a0)
    ld s10, 80(a0)
    ld s11, 88(a0)
    ret
.size gflux_leave_kernel,.-gflux_leave_kernel
.section .note.GNU-stack,"",@progbits
