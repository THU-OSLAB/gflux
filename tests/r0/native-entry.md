# Native R3 entry and timer protocol

R0 owns privileged x86 execution and delegation. R3's Linux kernel and its
applications both execute at CPL3; MPK distinguishes their domains by default.
The native guest does not execute hardware UINTR or UIRET.

## Responsibility boundaries

| Owner | Responsibility |
| --- | --- |
| `kernel/irq.c` | Notification dispatch, Linux IRQ entry/exit, task/frame ownership |
| `kernel/exception.c` | Synchronous entry, Linux MM resolution, fixups and signals |
| `include/asm/entry.h` | Shared source-domain and audited transition-PC classification |
| `kernel/fpu.c` | Kernel FPU use and task fork lifecycle |
| `kernel/return.c` | Per-CPU committed record, registration and return protocol |
| `mm/return.c` | Per-task read-only operands, per-mm mappings and deferred reclamation |
| `kernel/timer.c` | R3 clockevent programming and local delivery claim |
| R0 sidecar | Poll deadlines, atomically expire each arm, send its notification once |

Exception-specific XOL single-step completion and rejected PKRU gate recovery
remain explicit exceptions to the shared source classification. They are not
general permissions to trust an application-selected RIP or RSP.

The committed return invariants have not changed: R0 normalizes an interrupted
return window against the registered record and actual root/task. Normal R3
returns use POPFQ/POP/JMP. TF/RF and invalid targets still take the explicit
R0 full-context path. In particular, this refactor does not eliminate the RF
slow path on ordinary page faults.

## Shared one-shot timer

Reference inspected read-only on 5418:
`flux-sosp26-ae/flux/flux/io/iok_client.c:flux_iok_client_timer_set_oneshot`.
That implementation arms/disarms a shared deadline with a release store and
claims a pending delivery with CAS; neither operation is a host syscall.
Its iokd retry logic is **not** imported.

Each R3 CPU owns permanent kernel-key per-CPU storage occupying a dedicated
64-byte cache line. A single TimerRegister syscall publishes its address to
R0 after mapping validation. Subsequent registrations may repeat that address
but cannot replace it while the sidecar could still hold a reference.

The shared u64 state is zero (disarmed), an absolute TSC deadline (armed), or
that deadline with bit 63 set (delivery pending). R3 serializes its writes with
local software IRQ exclusion. R0 and R3 use atomic operations on this word:

1. R3 arms or cancels with a release store. Clockevents supplies TSC ticks,
   avoiding ns-to-tick division and any R0 call on this path.
2. Sidecar load/CAS changes an expired arm to pending. Only a successful CAS
   sends an IPI. Pending entries are never periodically resent.
3. R3 claims pending with CAS to zero before calling the Linux event handler.
   The handler may then arm its next deadline locally.

If a rearm wins before an old sidecar CAS, that CAS fails. If it wins after
expiry but before the old IPI arrives, the old delivery cannot clear the new
unexpired arm. If the new arm has itself expired, an older coalesced notification
may legitimately claim it; its later IPI is harmless. Cancellation clears both
armed and pending state. No correctness argument assumes hardware IPIs are lost.

The programming floor is 1 microsecond instead of the inherited 50 microseconds.
This is **not** a 1-microsecond delivery guarantee: the existing sidecar polls
at 500 kHz (2 microseconds), and interrupt/handler/return costs remain.

`GFLUX_PATH_TIMER_SYSCALLS` now counts registration only. Standalone C ABI
tests cover expiry, claim-once, stale CAS, cancel and rearm. Rust tests exercise
the actual sidecar deadline implementation with the same state encoding.

## Native-only build and unsupported facilities

The primary artifact is x86-64 `gflux.elf`; `make install` installs it under
`boot/` and exports headers. Env CALL entry, its return path, unused allocation
exports, signal-doorbell OCI ABI, PE output and compatibility-only defconfig
are retired. Native application CALL/rewrite gates remain live and unchanged.
OCI init and its virtio transports live in `userspace/oci-init/`.

There is no host syscall fallback. Port I/O permission requests explicitly
return EOPNOTSUPP after argument/privilege checks, and attempted application
port instructions remain denied. No shared CPL3 IOPL escalation is performed.
`PR_SET_TSC(PR_TSC_SIGSEGV)` returns EOPNOTSUPP rather than reporting a
restriction that R0 does not enforce; TSC-enable and mode query remain valid.

FNET and SPDK are retained, not silently migrated or enabled. Architecture
headers now live directly under `asm/`, preserving gFlux IRQ/per-CPU
implementations; core implementations live directly under `kernel/`.
MM syscall transactions, basic assembly routines and accelerated algorithms
live under `mm/`, `lib/` and `crypto/`, respectively.

IRQ entry scratch has no cross-CPU writer and is released before scheduling
or enabling nested notification delivery. Its BTS/BTR reentrancy guard uses
ordinary CPU-local instructions, not locked inter-CPU RMWs. The build checks
reject reintroducing LOCK prefixes there or direct R0 gates in clockevent
arm/cancel/claim, as well as UIRET/IRET instructions in the R3 entry object.
