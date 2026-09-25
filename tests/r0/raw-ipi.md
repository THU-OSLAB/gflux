# Ring0 x2APIC baseline

Build **on the measurement host**, never locally:

```sh
GFLUX_R0_FEATURES=raw-ipi-bench GFLUX_BUILD_JOBS=16 ./scripts/build-r0.sh
```

Run the R0-only ISO with at least three vCPUs. Pin BSP, sender vCPU1 and
receiver vCPU2 to three distinct physical cores on the same socket, for example
`--host-cpus 20,4,5`. Use KVM with x2APIC/IPIv. Do not run builds concurrently.
The shared runner `tests/bench-direct-ipi.sh` accepts `GFLUX_BENCH_KIND=raw`
and performs three separate boots by default. Set `GFLUX_ENV`, `GFLUX_IMAGE`
and `GFLUX_HOST_CPUS=20,4,5`; its backend CPU defaults to CPU0.

Before the ordinary boot tests, two APs stay in ring0. The sender directly
writes x2APIC ICR with production MFENCE/LFENCE publication ordering. The
receiver's dedicated vector saves only three GPRs, timestamps, EOIs, timestamps
again, restores registers and IRETQs. No syscall, common dispatcher, SWAPGS,
PKRU, FPU, R3 delegation, Linux handler or timer is involved. One IPI is sent
per handshake, without retries. The receiver publishes completion after
returning to its polling loop; the next send waits for that publication.

64 warmups and 1024 samples are reported in invariant **TSC ticks**, not actual
core-clock cycles. `send-to-entry` includes stamp/register preparation, the
publication fences, ICR write, delivery, architectural interrupt entry, three
pushes and the entry stamp. It is an upper bound on propagation, not a pure
hardware timing. `eoi-stamp-to-resume` includes the assembly epilogue, IRETQ,
poll-loop detection and its timestamp. Separate per-stage medians do not add.
Cross-CPU TSC order is checked; that does not substitute for calibrating small
clock offsets. Report any traced exits separately from untraced timings.

The feature and dedicated IDT gate are absent from production builds. The
normal boot regressions run after the probe, checking that APs continue into
their usual CPL3 execution.
