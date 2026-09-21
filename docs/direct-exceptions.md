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
sleeping in MM. Executable mode commits validated shared software PTEs through
the native guest-MM services. A task-owned fault transaction observes commits
made by the Linux PTE setter; it avoids a duplicate projection when the fault
already installed the hardware mapping. If a present software PTE has lost its
hardware alias, the resolver repairs that alias under the Linux mmap lock.

Both the Linux library kernel and its applications run at CPL3. Consequently
hardware PF error bit U/S does **not** identify an application. Entry glue
sets `pt_regs.umode` from the interrupted gFlux execution domain and preserves
the original PKRU/FS/FPU state. The r0 entry places the full frame directly on
the interrupted Linux task's stack; no CPU-owned r0 fault slot survives the
handoff. The handler can sleep and schedule another task, including one which
also faults. Software IRQ enable state is captured separately from hardware
RFLAGS.IF. Kernel atomic faults stay masked and take exception-table fixups.
Application exit uses Linux signal/reschedule work before committing the final
register state through the checked r0 context-resume ABI. The non-MPK init
fixture now verifies user faults and a SIGUSR1/rt_sigreturn round trip with
FS/SIMD preservation; broader exception/signal coverage remains.

## Task-owned entry and return

`SERVICE_EXCEPTION_REGISTER` registers a versioned 64-byte description of the
handler and the per-CPU pointers to Linux's current stack top and execution
mode. Per-CPU relocation rebinds it. r0 allocates a 208-byte `gflux_guest_context`,
aligned xstate storage and a C call frame below the interrupted task RSP (or
below its reserved user-register slot), preserving the 128-byte red zone and
checking 16 KiB of handler headroom. The context contains all 15 GPRs, IP/SP,
RFLAGS, FS base, PKRU, vector/error/address and software IRQ/domain flags.
Linux saves/restores xstate on that task's stack before allowing scheduling.
GS remains the runtime's reserved per-CPU ABI, not application TLS.

`SERVICE_CONTEXT_RESUME` snapshots the caller's packet, rejects invalid
version/size, noncanonical addresses, privileged RFLAGS and invalid PKRU, and
forces CPL3 selectors plus hardware IF. Canonical supervisor/unmapped addresses
remain legal register values: access must fault at CPL3, not inside r0's IRET.
The caller cannot select CR3 or CPL0. Pending software IRQs may interpose on the
prepared destination frame. Syscall and notification returns use this same ABI;
the executable Linux entry object contains no hardware UIRET.

Linux notification delivery appends original PKRU to the four-word synthetic
UINTR frame (48 bytes total). r0 releases its notification claim before entry,
leaving software IRQs disabled. Linux copies GPRs and xstate to task-owned
storage before enabling them. Nested delivery grows below the saved task RSP,
not below the temporary per-CPU landing stack. The old private return slots and
fixed-count success gates are used only by r0 boot probes and rejected after
Linux handoff.

Control packets, landing frames and serial buffers are copied through validated
physical backing rather than dereferencing a shared virtual address after a
permission check. This prevents a concurrent kernel-vmalloc unmap from faulting
inside r0. Hardware page-table frames are retained and backing remains leased;
instance teardown/reassignment still needs a complete lifetime protocol.

Installed direct exception entries cover DE, DB, BP, OF, UD, TS, NP, SS, GP, PF,
MF, AC and XM. This is not complete NMI/double-fault/#NM hardening. There is one
hardware fault delivery, no host signal round trip; mapping commits and the
final context return still require guest gates. No PF performance improvement
over Flux is claimed from functional tests alone.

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
configurations. Rust unit tests validate the resume packet and stack placement;
C static assertions check the cross-language layouts.

`CONFIG_GFLUX_GUEST_SELFTEST` runs a real Linux reader kthread with an owned mm.
A shmem page fault blocks on a folio held until another kthread runs. That
second task borrows the same mm and faults on an anonymous page while the first
fault is asleep. Assembly checks GPRs, FS, XMM0, MXCSR and condition/direction
flags across return. The test also revokes/repairs an existing hardware alias
and checks IRQ-disabled `get_user()` fixes up with `-EFAULT`. This covers at
least four actual Linux page faults, not just r0's synthetic boot probe.

Run `GFLUX_EXPECT_R3_FAULT=1` with the Linux image in `scripts/smoke-r0.sh` to
require the complete test marker and reject warnings or unexpected panics.
This stage gate permits a later missing-init panic and does not alone prove
application success. `GFLUX_EXPECT_R3_REGRESSION=1` additionally requires the
non-MPK application's user-fault, signal/FS/SIMD, JIT and fork/COW checks, and
rejects any panic; see `guest-rewrite.md`. Full Linux SMP, MPK application entry
and security hardening remain unverified. The native MPK rewriter must supply
residual emulation without reintroducing the removed host SIGILL receiver.
