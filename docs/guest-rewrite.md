# Guest executable rewriting and runtime pages

The non-MPK executable configuration now runs the real initramfs ELF through
Linux exec, rewritten syscalls and ordinary application returns. It does not
forward application syscalls to the host or replace them with r0 syscalls.

`kernel/guest_runtime.c` allocates immutable Linux-owned backing for the RX
zero-page syscall slide and the read-only `0x100000` entry table. Special VMAs
fault these pages into each Linux mm using the native page-table projection.
The original Flux entry-table layout and 512-slot zero-page convention are
preserved, including the no-stack signal-restorer trampoline. Guest mode needs
no legacy per-CPU UIRET/flags-return region: its context-resume ABI handles
those returns. Application mapping/protection wrappers reserve these addresses.

## Decoder and mm lifecycle

`kernel/x86/guest_rewrite.c` adapts the inspected Flux syscall/red-zone policy
using Linux 6.6's existing x86 instruction decoder, also used by the port's XOL
code. Unlike host libopcodes, this decoder needs no process-global lock. The
surrounding writable/NX-to-executable transaction remains serialized per mm.

Canonical two-byte SYSCALL becomes CALL through RAX. Restorer sequences use
the no-stack jump path. Operand bytes containing the syscall encoding are not
rewritten. Decoded RSP displacements are adjusted only in linear regions
containing syscalls; ambiguous/compressed red-zone forms and cross-page syscall
patches fail closed. All-zero incomplete ELF page padding is accepted; other
decode failures are rejected. This is not a claim of decoding equivalence with
every libopcodes version or arbitrary executable data layout.

Original bytes are recorded in `mm_context` and restored before rewriting
again or returning executable mappings to writable state. Records are deep
copied during fork. Fork takes the same per-mm transaction lock before the
parent mmap lock, so a child cannot inherit an intermediate rewrite. Record
storage has its own short mutex; user copies never hold it and may fault or
sleep. Committed internal unmaps discard records too, including `brk` shrinking
an executable heap. This happens after the unmap's point of no return, not in
the speculative `arch_unmap` hook. An epoch detects unmaps during analysis or
patching, causing the caller to retain NX permissions on failure.

The current backend takes a full byte snapshot and has no shared rewrite-plan
cache. Allocation/decoder cost and contended fork/rewrite behavior still need
measurement and optimization. No performance advantage follows from the
functional tests.

Native transactions now publish an owning range, drain earlier kernel copies
through per-mm SRCU, and reject competing uaccess/GUP operations. The MPK
protection adapter uses R0 BEGIN/END rather than the host rekey ioctl, with
temporary keys inherited by fault repair and retained until final permissions
are installed. See `rewrite-transactions.md` for page-reference admission,
failure cleanup, tests, and remaining security/compatibility restrictions.

## Runtime regression scope

Run the default fixture with:

```sh
GFLUX_R3_ELF="$PWD/build/r3-image/gflux.elf" ./scripts/build-r0.sh
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_EXPECT_R3_REGRESSION=1 \
  GFLUX_ACCEL=kvm GFLUX_CPUS=4 ./scripts/smoke-r0.sh
```

This includes the kernel sleeping-fault test and requires the application to
verify anonymous user faults, syscall red-zone preservation, FS and XMM0 across
a SIGUSR1/rt_sigreturn round trip, repeated JIT RX/RW transitions with original
syscall-byte restoration, fork/COW and independent child rewrite records,
wait/reap, munmap, executable-heap `brk` shrink/reuse, and SIGSEGV termination of
a child attempting to execute a rejected/NX rewrite range. The ELF input contains
normal syscall instructions and uses no private r0 services. PID 1 then sleeps
in `pause`; warnings, panics or a failed regression reject the test.

This remains one Linux CPU on a multi-vCPU r0 VM, not Linux SMP coverage. The
fixture now uses ordinary low static ELF addresses. Static musl/glibc tests add
CRT, TLS, pthread/futex and fork/exec coverage; see `libc-compat.md` for their
precise scope and the randomized-heap admission fix. General loader/workload coverage
is pending.
MPK application rewriting explicitly returns `-EOPNOTSUPP`: the full native
scanner, residual emulation, entry-integrity checks and remaining transaction
audit must be completed before enabling that configuration. Passing this
non-MPK regression does **not** establish secure-container isolation.
