# Diagnostic schbench wakeup splitting

`../apps/schbench-wakeup-trace.patch` applies to the AE benchmark whose SHA256 is
`8ea7f5e03b3b631e483e9ba124519b576081f96bfed9bc31ae6db3cbfd448f13`.
Apply it to an independent source copy, never the reference AE checkout.
Compile and run on the measurement host, using the same fixed Flux libc and
`schbench-init.c` PID1 wrapper as the canonical guest experiment. Rename the
benchmark's main with `-Dmain=schbench_main`; the wrapper supplies the usual
`-m 1 -t 15 -r 30 -C -M 0 -W 1-15` arguments. This diagnostic supports that
message-list mode, not the separate fixed-RPS or pipe modes.

The patch does not change affinity or scheduling policy. It adds:

- a TSC stamp just after the message thread's batch clock read;
- a TSC stamp immediately before each worker's `fpost`, not at hardware IPI;
- bounded per-worker records for wake latencies above 100 us;
- CPU snapshots before enqueueing and after the measured wakeup;
- intervals covering periodic benchmark-stat collection/output.

Records are printed only after workers have joined. Each worker owns its own
64-entry buffer; the parent touches those buffers before spawning workers.
Output includes overflow counts, iteration number and shutdown state. A
shutdown event or missing/stale post timestamp must not be treated as a normal
message wakeup. CPU snapshots do not identify every intervening migration.

`post - batch` measures the instrumented batch prefix; `resumed - post` includes
the futex operation, receiver scheduling, worker clock read and trace overhead.
The original nanosecond latency uses the AE clock read, while the added fields
are invariant TSC ticks. Compare their totals and use the guest's calibrated
TSC rate before attributing time. Do not label either segment as APIC latency.

This patch changes structure/code layout and adds CPU queries, stores and
serialized timestamps. Its percentiles/RPS are **diagnostics, not headline
performance results**. Run optimizations with the original unmodified binary
for matched A/B. In particular, `-W 1-15` sets an inherited common affinity
mask; it does not individually bind worker i to CPU i. Do not silently change
that policy to eliminate startup placement effects.

## Wake-list versus direct activation control

Compile the PID1 wrapper with `SCHBENCH_DIAGNOSTICS` and
`SCHBENCH_WAKE_QUEUE_AB` to compare the two existing Linux activation paths
inside one guest image. It requires guest SCHED_DEBUG/debugfs and verifies
`TTWU_QUEUE` initially enabled. The wrapper forks a fresh benchmark process
for each 30-second run in on/off, off/on, on/off order; the parent never calls
the benchmark, so each child inherits pristine benchmark globals. Every
setting is read back, children must exit successfully, and the original flag
is restored afterward (also on a recoverable experiment error).

Only the guest's `/debug/sched/features` is written. Host scheduler/KVM
settings are not touched. The final marker must be
`[gflux-wake-queue] restored=1 result=0`, with six completed runs. A PID1
failure or missing marker invalidates the experiment.

This changes the wrapper and fork lifecycle compared with the canonical
single-run PID1 test, and its linked program layout can change throughput.
Compare modes within this image, not its absolute values against older builds.
The global feature toggle is a diagnostic, not a production recommendation:
any implementation needs to preserve affinity, hotplug, on_cpu ordering and
runqueue locking, and consider cross-cache and overcommitted systems separately.
