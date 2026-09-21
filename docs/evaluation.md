# Evaluation plan and data discipline

## Bring-up microbenchmarks

`scripts/bench-r0.sh` repeatedly boots a fresh VM and emits one CSV row per
run. KVM mode refuses to run without an explicit one-to-one host CPU list. Each
row records the host, accelerator, vCPU count and mapping, plus guest TSC
samples for:

- one delegated #PF per worker, measured from r0 exception handling through
  ring-3 handling, direct lent-PTE update, r0 validation/revocation, hardware
  instruction retry, and the success gate;
- 64 IPI notifications, measured from BSP LAPIC send through the synthetic
  ring-3 handler and validated r0 return gate.

These numbers validate paths and expose regressions. They are not paper results
until CPU frequency, isolation, warmup, repetition count, VM-exit counters, and
confidence intervals are controlled.

## Required comparative evaluation

The paper evaluation must run Flux, gFlux, PVM, and nested Linux/KVM under the
same physical CPU/memory placement. Planned measurements include syscall and
context-switch latency, timer/IPI latency, minor/major PF components, fork/COW,
multi-process scaling, hackbench, Nginx/Redis, and application compatibility.
Report median/p95/p99 cycles or latency, VM exits, host syscalls, and
core-normalized throughput. DPDK/SPDK and hostfs remain outside the first
milestone.

