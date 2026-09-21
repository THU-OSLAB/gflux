# Direct exception delivery into gflux-r3

`arch/gflux/kernel/fault.c` replaces the copied host signal receiver. Its
exported entry is `gflux_handle_exception(pt_regs, gflux_exception)`, with the
hardware vector, fault address and error word described by
`include/uapi/asm/gflux_exception.h`. There is no host `siginfo`/`ucontext`
argument, host signal stack, deferred fault slot, or synthetic signal-UINTR
round trip in this interface.

The Linux MM path follows this tree's native `arch/x86/mm/fault.c`: try the
per-VMA RCU read lock for application faults, then use
`lock_mm_and_find_vma()` and `handle_mm_fault()` with Linux retry/completion
ownership of the locks. Writable VMAs admit COW write faults; read protection,
execute permission, PROT_NONE and pkey violations remain errors. Retry,
userfaultfd, OOM and poisoned-memory results follow Linux control flow. Kernel
uaccess in an atomic/IRQ-disabled context uses the exception table instead of
sleeping in MM. The resolver does not repair host aliases; the remaining
`mm/mmu.c` projection backend must still be replaced by validated hardware
page-table operations.

Both the Linux library kernel and its applications run at CPL3. Consequently
hardware PF error bit U/S does **not** identify an application. Entry glue must
set `pt_regs.umode` from the interrupted gFlux execution domain and preserve
the original PKRU/FS/FPU state. For a potentially sleeping fault it must first
move the full frame to task-owned protected storage and detach the CPU-owned
r0 entry slot. The new handler can enable software IRQ delivery for application
faults; exit must process Linux signal/reschedule work and commit the final
register state through the r0 exception-return ABI.

The old host receive entry, signal queue/control-signal decoder, signal-depth
pinning, host `rt_sigreturn` branch, and signal-to-UINTR assembly trampoline
have been removed. `kernel/x86/signal.c` remains: it builds and restores Linux
**application** signal frames. It now records vector/error/CR2 diagnostics from
direct exceptions in those frames. The MPK XOL and I/O adapters operate on
`pt_regs` plus typed exception metadata rather than host `sigcontext` copies.

## Verification and outstanding integration

The executable permission-policy test covers COW, PROT_NONE, instruction
permission and pkey rejection, plus U/S-independence across all permission and
six-bit PF-error combinations. Linux object builds check the ordinary and MPK
configurations. These are not runtime coverage of Linux MM: Linux has not yet
booted under r0. The loader, direct entry/exit assembly, general register-return
validation and hardware MM backend remain required. In particular, the old
host SIGILL residual-decoder callback was removed; the guest executable
rewriter must supply any required residual emulation without reintroducing a
host signal path. Inherited notification UIRET returns still need their
separate r0 completion/continuation ABI.
