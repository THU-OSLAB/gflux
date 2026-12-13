/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* Shared wire registry: Rust variant, C/assembly name, operation number.
 * Intentionally no include guard: consumers define GFLUX_HOST_OP.
 */
GFLUX_HOST_OP(ConsoleRead, CONSOLE_READ, 1)
GFLUX_HOST_OP(ConsoleWrite, CONSOLE_WRITE, 2)
GFLUX_HOST_OP(CpuStop, CPU_STOP, 3)
GFLUX_HOST_OP(TimerRegister, TIMER_REGISTER, 4)
GFLUX_HOST_OP(SwitcherState, SWITCHER_STATE, 5)
GFLUX_HOST_OP(SetGsBase, SET_GSBASE, 6)
GFLUX_HOST_OP(MmCreate, MM_CREATE, 7)
GFLUX_HOST_OP(MmDestroy, MM_DESTROY, 8)
GFLUX_HOST_OP(MmSwitch, MM_SWITCH, 9)
GFLUX_HOST_OP(MmInvalidate, MM_INVALIDATE, 10)
GFLUX_HOST_OP(PciRead, PCI_READ, 11)
GFLUX_HOST_OP(PciWrite, PCI_WRITE, 12)
GFLUX_HOST_OP(MmioClassify, MMIO_CLASSIFY, 13)
GFLUX_HOST_OP(MsixRead, MSIX_READ, 14)
GFLUX_HOST_OP(MsixWrite, MSIX_WRITE, 15)
GFLUX_HOST_OP(IrqBind, IRQ_BIND, 16)
GFLUX_HOST_OP(IrqUnbind, IRQ_UNBIND, 17)
GFLUX_HOST_OP(Halt, HALT, 18)
GFLUX_HOST_OP(ImagePrivate, IMAGE_PRIVATE, 19)
GFLUX_HOST_OP(Post, POST, 20)
