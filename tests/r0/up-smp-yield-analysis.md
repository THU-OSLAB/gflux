# Why an SMP kernel slows a single-CPU yield benchmark

2026-10-05. The main difference is present with only one Linux R3 worker
online. Additional workers have a much smaller effect in this workload.
The evidence does not support LLC capacity or DRAM competition from extra
workers as the dominant explanation.

## Controlled comparison

All images use source `799c6c453269db9ddc6dc8d6a7b26f4003c7c6bc`,
`PREEMPT_NONE`, `HZ=100`, `noautogroup`, compact PIC, MPK, kernel rseq,
and glibc automatic rseq registration. Cgroup and other existing features
remain enabled. Selftests and timing probes are disabled. UP and SMP differ
in the architecture configuration and its selected implementations.

The SMP one-worker and three-worker cases use the **same frozen ISO**.
Only the outer vCPU count and host CPU assignment change. The UP and SMP
one-worker cases both use two outer vCPUs: one R0 sidecar on physical CPU2
and one R3 worker on physical CPU3. The three-worker case uses host CPUs
2–5, with the same sidecar and benchmark CPU. All guests have 8 GiB outer
RAM and the same 2,013,130,752-byte Linux RAM lease. All benchmark threads
and children inherit guest CPU0 affinity, so no worker yield runs on another
guest CPU. The backend remains on physical CPU0.

The host is a 24-core Xeon Gold 5418Y with one thread per core and one
socket/NUMA node. CPUs 0–23 share its 45-MiB LLC. CPUs 2–5 retain fixed
2-GHz min/max limits and turbo is disabled.

Five repetitions rotate variant order and alternate case order. Each case
starts a fresh VM. No concurrent VM, compiler, or perf sampling is used.
The original Flux AE benchmark ELFs, one-million-yield thread case, and
`bench_multiproc yield 4 5000` process case are unchanged.

| Kernel / online R3 workers | Thread median cycles/op | Process median cycles/op |
| --- | ---: | ---: |
| UP / 1 | 866.31 | 3821.70 |
| SMP / 1 | 1244.02 | 4460.22 |
| Same SMP image / 3 | 1251.62 | 4497.32 |

The SMP-one-worker minus UP difference is 377.71 thread cycles and 638.52
process cycles. Adding two workers to the same SMP image changes medians
by only 7.60 and 37.10 cycles respectively, about 0.6% and 0.8% of the
SMP-one-worker medians. Those small changes overlap run-to-run variation;
they cannot be assigned precisely to any one cause.

All raw output is retained, including a 1278.18-cycle first UP thread
sample. The UP thread range is 821.08–1278.18, SMP-one-worker is
1242.67–1250.77, and SMP-three-worker is 1199.32–1303.32. Process ranges
are 3778.83–3892.98, 4396.77–4509.03, and 4438.61–4536.09. The conclusion
uses the medians without discarding samples.

Evidence is on target NFS under
`/mnt/u/tiankaifu/flux-gr3-yield-fault-20261005/measurements/smp-up-matrix/`.
`metadata/measurement.json` pins profiles, images, configs, launcher and
benchmark hashes; `metadata/topology.json` records host topology. The runner,
30 OCI bundles, commands, boot logs, all samples, and summaries are retained.
Boot logs confirm two/four outer CPUs, one/three Linux workers, the common
RAM lease, one guest NUMA node, and the requested command line.

## What affinity does not remove

Binding a workload to CPU0 prevents its migration. It does not rebuild an
SMP kernel as UP or remove synchronization needed by the other supported
CPUs. Current source/config differences include:

- `LOCK_PREFIX` is compiled into gFlux atomic bit operations whenever
  `CONFIG_SMP=y`. It remains in the one-worker SMP image. Locked operations
  have costs even when nobody else is contending for the same flag.
- UP selects Tiny SRCU/RCU; SMP selects Tree SRCU/RCU. The admitted rseq
  user-copy guard runs on yield return. Tree SRCU increments per-CPU reader
  counters and executes a full `smp_mb()` at both reader entry and exit.
  gFlux implements that barrier with a locked stack operation. Tiny SRCU
  uses its simpler nesting counters instead.
- SMP selects `CONFIG_SCHED_MM_CID=y`; the scheduler invokes
  `switch_mm_cid()` and maintains concurrency IDs used by rseq. This work is
  absent in the UP configuration.
- Runqueue synchronization, per-CPU GS/GOT access, and other SMP/NUMA-aware
  scheduler and memory-management paths remain compiled in.

These are verified implementation differences and candidates for the
additional cost. This comparison isolates their combined configuration
effect; it does **not** measure each component's individual contribution.
No synchronization is removed to obtain these results.

## Why idle workers can still matter

gFlux has no blocking architecture idle implementation here. Linux's weak
`arch_cpu_idle()` enables polling, and `cpu_idle_poll()` repeatedly checks
its task's reschedule flag. An idle worker therefore still executes code.
Timers, RCU, wakeups and shared kernel data can also produce coherence
traffic despite the benchmark's fixed affinity. Such activity can affect
cache state and package resources.

However, the large gap remains when those two additional workers do not
exist. This rules out competition from them as the main cause in this
experiment. It does not rule out cache or code-layout effects intrinsic to
the larger SMP kernel, nor does it establish a DRAM-bandwidth or LLC-miss
breakdown: those counters have not been measured for this comparison.

The actionable priority is to profile the SMP synchronization, SRCU and
MM-cid paths under controlled sampling before pursuing LLC/DRAM contention
as the main explanation. The earlier 100k-cycle perf sampling changed the
scheduler's actual switch ratio; the lower-rate evidence and its limits are
documented in [yield-optimization-progress.md](yield-optimization-progress.md).

The general UP/SMP locking distinction is described in the
[Linux locking guide](https://www.kernel.org/pub/linux/kernel/people/rusty/kernel-locking/x109.html).
The exact behavior above is established from this repository's Linux v6.6
sources and measured images, rather than inferred solely from that guide.

The subsequent [FPU/cache measurements](yield-fpu-cache-analysis.md) count
actual save/restore paths and hardware cache events with controlled,
non-sampling windows. They do not support frequent full AVX-512 saves or
a large data-cache eviction cliff as the main explanation for this workload.
