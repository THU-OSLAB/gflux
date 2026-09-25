# Cache-local wake hook

Approved and integrated on 2026-09-25. The generic change is maintained in
`patches/linux/0002-sched-cache-local-wake-policy.patch`, listed in `series`;
the gFlux override lives in `arch/gflux/include/asm/smp.h`. No R0 ABI changes.
`cache-local-wake-proposal.patch` is the historical, pre-integration draft,
not an additional patch to apply.

The generic hook defaults to true. gFlux opts out only after the scheduler has
checked CPU activity, allowed affinity and shared-cache membership. Cross-cache
wakes retain the existing asynchronous policy. Declining the wake-list does
not bypass synchronization: the existing on_cpu acquire wait, runqueue locking,
activation and reschedule machinery still execute.

This trades sender work/waiting for lower cache-local latency on dedicated
vCPUs. It is not a promise of improvement under host overcommit, a change to
hardware interrupt reliability, or a global TTWU_QUEUE disable.

Run the policy test **on the build host**, not on the local editing machine:

```sh
python3 tests/test-wake-hook.py
```

It copies two source files into a temporary fixture and reverses the maintained
generic patch there, leaving the real tree unchanged. It extracts the original
and integrated predicates and compiles them against mocks of CPU activity, affinity,
cache membership, current/target CPU and runnable count. Each variant executes
96 cases. For the build-host GCC/O2 configuration it also requires default-hook
predicate machine code to match the original byte for byte.

These are policy-selection tests, not concurrency proofs or a substitute for
runtime regressions. The disposable 17-vCPU copy separately runs 16-Linux-CPU
MPK/fault/fork/MM/SMP regressions, plus a private-cache guest model exercising
the unchanged cross-cache path. Synthetic cache models do not validate an
actual multi-socket machine. Performance evidence predates this packaging and
is recorded in `ipi-schbench-results.md`.

Build checks validate reverse application of every patch in the Linux series.
Do not substitute the earlier experiment-only patch, which was deliberately
scoped to a disposable gFlux build.
