# Why an SMP kernel slows a single-CPU yield benchmark

2026-10-05. The main difference follows the compiled UP/SMP configuration
of Linux R3. It is present with only one R3 worker online. A subsequent
factorial comparison keeps that worker and the R3 ELF fixed while starting
two or four R0 CPUs; extra R0 CPUs do not reproduce the large thread gap.
Additional R3 workers have a much smaller effect in this workload.
The evidence does not support LLC capacity or DRAM competition from extra
workers as the dominant explanation.
Subsequent fixed-image ablations identify SMP-only PELT load accounting
and synchronization as the dominant costs, explaining about 84% of the
matched thread gap. They retain automatic rseq registration during the
component study; the remaining small gap is not assigned to a specific
instruction or cache effect.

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

## Separating R0 startup from the R3 configuration

Running the same benchmark under the earlier UP/SMP profiles changes both
the R3 kernel configuration and the number of outer CPUs. The default R0
startup brings up all APs, leases non-BSP cores, and passes the complete
worker mask to Linux. `start_linux()` supplies its population count to
`image::prepare_runtime()`. Thus the outer CPU count normally also changes
the number of Linux workers; those profiles alone cannot attribute the
gap specifically to R0 startup.

A temporary R0 diagnostic limits **only the Linux handoff** to the first
leased worker. AP startup, online masks, core leases, mailbox checks and
sidecar initialization are retained. Extra APs remain in R0's existing
wait path rather than becoming Linux workers. The diagnostic does not
remove runtime authorization, FPU, rseq or TLB synchronization. It was
built on the target and its source was restored after freezing the images.

Both diagnostic ISOs contain the same R0 ELF, SHA-256
`3da1975d9d0c7cea21188152a7e4f4b9fdac614b0efee7611c064f6d292cbbed`.
Their R3 ELFs are extracted unchanged from the production `up-fpu-helpers`
and `smp-analysis` images. Within each UP or SMP pair, the entire ISO is
identical; only the requested outer CPU count and host CPU list differ.
Every benchmark runs on the same physical CPU3, with exactly one Linux
worker. Other settings and the original AE binaries match the comparison
above. No perf instrumentation, concurrent build or VM is used.

Five repetitions per cell and case, rotating order and alternating cases,
give 40 fresh VM runs. All passed; no samples were discarded.

| R3 kernel | R0 CPUs online | R3 workers | Thread median cycles/op | Process median cycles/op |
| --- | ---: | ---: | ---: | ---: |
| UP | 2 | 1 | 866.84 | 3833.25 |
| Same UP image | 4 | 1 | 858.63 | 3821.93 |
| SMP | 2 | 1 | 1233.31 | 4418.22 |
| Same SMP image | 4 | 1 | 1229.82 | 4471.45 |

At fixed R0 CPU count, changing the R3 kernel configuration adds 366.47
or 371.19 thread cycles/op. At fixed R3 ELF, starting two more R0 CPUs
changes the thread median by -8.21 or -3.49 cycles/op, below 1%, with
overlapping sample ranges. This reproduces the roughly 800-to-1200
observation as a R3 configuration effect, without attributing it to the
mere presence of additional R0 CPUs.

Process medians change by -11.32 or +53.23 cycles/op when adding R0 CPUs;
the ranges overlap here too. This experiment does not establish that
extra R0 CPUs have zero cost for every workload, or allocate the compiled
SMP overhead among individual paths.

Target NFS evidence is under
`/mnt/u/tiankaifu/flux-gr3-yield-fault-20261005/`:
`measurements/r0-r3-factorial/` retains the runner, image/config/benchmark
hashes, commands, all 40 outputs, samples and summaries;
`diagnostics/r0-r3-factorial/` retains diagnostic source snapshots and
`audit.json`. The audit checks every boot's R0 online count, single-worker
handoff, RAM lease, command line and benchmark affinity; it rechecks all
artifact hashes, identical R0 ELFs, production-identical R3 ELFs and source
restoration. These are diagnostic images, not replacement production images.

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
- SMP's CFS `update_load_avg()` updates PELT entity/runqueue statistics.
  `put_prev_entity()` and `set_next_entity()` call it during an ordinary
  switch. Its UP implementation omits that accounting. Pinning a task
  does not remove the compiled statistics needed for SMP load management.

These are verified implementation differences and candidates for the
additional cost. This comparison isolates their combined configuration
effect; it does **not** measure each component's individual contribution.
No synchronization is removed to obtain these results.

## Automatic rseq registration: a controlled ablation

A subsequent diagnostic keeps each production ISO and the original AE
benchmark ELF fixed, changing only `GLIBC_TUNABLES=glibc.pthread.rseq=1`
versus `=0`. Both kernels retain CONFIG_RSEQ and MPK. A common preload
constructor verifies glibc's exported rseq size and the current thread's
registered CPU ID before the benchmark starts; it adds no yield-loop work.
All cases use one Linux worker and two outer CPUs. Five rotating repetitions
per cell and case give 40 fresh, unsampled VM runs.

| R3 configuration / automatic rseq | Thread median cycles/op | Process median cycles/op |
| --- | ---: | ---: |
| UP / enabled | 864.39 | 3865.64 |
| UP / disabled | 668.02 | 3442.46 |
| SMP / enabled | 1243.34 | 4512.78 |
| SMP / disabled | 954.47 | 3849.19 |

Enabling registration costs 196.37 thread cycles/op on UP and 288.87 on
SMP. The UP/SMP gap is 378.95 with registration and 286.45 without it:
the difference of differences is 92.50 cycles/op, about 24.4% of the gap.
For process yield, the corresponding value is 240.41 cycles/op, about
37.1% of its 647.14-cycle gap. These are effects on the entire benchmark,
including parent activity, not isolated costs of one rseq or SRCU call.
MM-cid remains compiled into the SMP kernel even when glibc registration
is disabled; this comparison does not remove all rseq-related kernel work.

The remaining gap establishes that automatic-rseq return processing is
only part of the explanation. This is a diagnostic ablation, not a proposed
production configuration; full automatic rseq remains a requirement.
Target evidence is in `diagnostics/rseq-ablation/` under the NFS base above:
runner, constructor source/library, configs, hashes, all samples and
`audit.json`. All 40 runs pass; the audit verifies registered versus
unregistered state, CPU counts, common RAM lease and unchanged artifacts.

## Component attribution and the dominant root cause

Two temporary diagnostic kernels expose a single-worker-only control for
selected hot paths. Each study changes the control in a preload constructor,
using one frozen ISO for every diagnostic setting. This avoids rebuilding
the kernel between ablations. Original AE ELFs, MPK, automatic glibc rseq,
PREEMPT_NONE/HZ100/noautogroup, RAM and physical CPU3 are retained. Production
UP/SMP images run alongside the probes to quantify probe/layout overhead.

The first probe separates the inactive-rseq SRCU epoch, user-to-user
MM-cid bookkeeping, runqueue lock atomics and thread-flag atomic bitops.
Its three rotating repetitions per setting and case give 60 fresh VM runs.
The second adds PELT `update_load_avg()` and Tree RCU's scheduler notification,
giving 48 more runs. Incoming vruntime/EEVDF scheduling is retained when
PELT statistics are skipped. All runs pass; all probe source changes are
restored. These ablations do **not** establish general correctness and are
not production optimizations. A separate three-worker VM verifies that the
control refuses activation with EBUSY before the benchmark runs.

### Parent activity and actual switch counts

The original thread benchmark has two worker threads and a parent polling
with yield. Its one-million-operation denominator excludes parent calls.
The original process benchmark likewise includes parent activity in elapsed
time. A common destructor records getrusage counts after measurement:
RUSAGE_SELF includes the thread group; RUSAGE_CHILDREN includes reaped
process children. Child destructors do not print. Counts cover task lifetimes,
not exactly the timed interval, so they are a consistency check rather than
an isolated-switch measurement.

Thread runs show about 1.36–1.45 million actual switches for one million
denominator operations. The short-run medians must therefore not be
subtracted as if every variant did exactly one switch/op. Normalizing each
sample's elapsed cycles by its lifetime switch count gives this aggregate
in the second study:

| Setting | Median cycles / lifetime switch |
| --- | ---: |
| Production UP | 594.12 |
| Production SMP | 870.22 |
| SMP probe, no ablation | 860.22 |
| Skip PELT statistics only | 757.73 |
| Skip Tree RCU scheduler notification only | 849.06 |
| Skip the four synchronization/bookkeeping components | 740.79 |
| Skip all six components | 641.54 |

PELT-only savings remain about 102 aggregate cycles/switch after accounting
for the switch-count change. This rules out fewer switches as the sole
explanation. The first probe's individual aggregate reductions are about
51 for SRCU, 54 for runqueue locks, 13 for MM-cid and 18 for thread-flag
atomics. These are diagnostic contrasts; interactions and common work mean
they cannot be added as exact instruction costs.

### Hardware confirmation without sampling

The common constructor/destructor phase gate from the cache study measures
ten million worker operations. Guest-only hardware counters on physical
CPU3 include R0/R3/App execution. Counters are disabled during boot, and
all three grouped events run at 100% without sampling interrupts or
multiplexing. Each setting has three rotating fresh-VM repetitions. The
first probe has 12 counter runs; the second has 18.

Second-study medians per benchmark denominator operation:

| Setting | Guest cycles | Retired instructions | Retired locked loads |
| --- | ---: | ---: | ---: |
| Production UP | 863.90 | 2703.10 | 0.00016 |
| Production SMP | 1255.01 | 3431.17 | 10.19577 |
| SMP probe, no ablation | 1246.42 | 3530.25 | 10.23611 |
| Skip PELT statistics only | 1114.40 | 3098.41 | 10.27914 |
| Skip four synchronization/bookkeeping components | 1062.91 | 3338.28 | 0.00076 |
| Skip all six components | 924.49 | 2849.94 | 0.00083 |

`mem_inst_retired.lock_loads` counts retired loads with locked access, as
reported by this host's perf event catalog. It is not a lock-contention
counter. SMP has roughly ten such operations per denominator op despite
having only one Linux worker. Removing the four synchronization components
eliminates almost all of them and saves about 184 cycles/op in the same
probe. Removing PELT retains the locked-operation count but eliminates about
432 instructions/op and saves about 132 cycles/op. Thus these are two
distinct sources of overhead, not evidence of competing cores.

The relevant source paths are concrete: do_sched_yield() locks the runqueue,
then schedule()/__schedule() locks it again; rseq preemption sets
TIF_NOTIFY_RESUME and the return path consumes it; inactive-rseq copying
enters/exits Tree SRCU with two full barriers. MM-cid additionally updates
per-mm/per-CPU state. CFS updates the outgoing and incoming entities' PELT
statistics even though the benchmark never migrates.

The probe's matched UP gap is 382.52 cycles/op. The combined ablation removes
321.93 cycles/op, about 84.2%, leaving 60.59 cycles/op. This establishes
PELT/accounting and uncontended synchronization as the dominant root cause.
Tree RCU adds a smaller cost. The residual is not allocated among additional
SMP clock/per-CPU/MRU-list bookkeeping, instruction layout or cache effects;
the experiment does not claim an exact decomposition of every cycle.

Process yield is consistent with this conclusion: the second short-run
production medians are 3871.92 UP and 4544.01 SMP; the combined diagnostic
median is 3973.45. These remain whole-benchmark metrics with parent work.
This is not a reproduction of the paper's pointer-chasing capacity cliff
or a reason to remove full rseq, FPU or concurrency support in production.

Target evidence is under `diagnostics/yield-component-ablation/` and
`diagnostics/yield-pelt-ablation/`: original/probe source snapshots,
manifests, frozen ELF/config hashes, build logs, preload source, all 108
short runs and 30 PMU runs, lifetime counts, normalized summaries,
`audit.json`, `pmu-audit.json` and the multiworker rejection proof.
The ordinary build wrapper correctly rejected intentional generic-source
edits; diagnostic builds use direct Kbuild without changing the wrapper.
An initial default PREEMPT/HZ1000 probe was rejected before any VM ran and
is retained separately. The measured probes' configs match the frozen
production SMP config byte-for-byte. Restored source passes the existing
Linux-restoration check. Production images and runtime source are unchanged.
Default `build/gflux-with-r3.iso` and `build/gflux-oci.iso` caches are restored
to the frozen production SMP ISO. Probe kernel object caches remain build
artifacts and require rebuilding restored source before any future use.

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
the larger SMP kernel. The subsequent hardware-counter experiment below
measures cache events; it does not establish a DRAM-bandwidth breakdown.

The component study above establishes where most of the cost comes from;
any subsequent optimization must preserve load-accounting and concurrency
semantics. The earlier 100k-cycle perf sampling changed the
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
