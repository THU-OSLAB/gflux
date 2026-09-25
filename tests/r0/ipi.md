# Direct cross-core IPI benchmark

This is the single supported R0 IPI benchmark (`ipi-bench`). The former
`direct-ipi-bench` name, raw mode and always-on boot timing loop are retired;
there is no compatibility alias. Results are invariant TSC ticks.

This benchmark measures a minimal gFlux CPL3 sender notifying a different
CPL3 worker. It does not call `pthread_kill`, deliver a Linux signal, run an
R3 Linux IRQ handler, or load the old Flux module. The sender enters R0 through
the same tagged `SYSCALL` dispatcher used by R3; the receiver runs the freestanding
probe in `gflux-r0/src/perf/ipi.c`. Use an **R0-only** image so the test does not
depend on an embedded Linux image.

Build and run on 5418, never compile on the local editing machine:

```sh
GFLUX_R0_FEATURES=ipi-bench ./scripts/build-r0.sh
GFLUX_ENV=target/release/gflux-env \
GFLUX_IMAGE=build/gflux-r0.iso \
GFLUX_HOST_CPUS=2,3,4,5 \
./tests/bench-ipi.sh
```

The benchmark uses the production notification opcode, common authorization,
dispatch and SYSRET path. There is no alternate INT transport or benchmark-only
syscall number. `ipi-path-probe` separately samples the real Linux receiver's
handler phases; it is not needed for this freestanding cross-core benchmark.

The runner requires noninteractive `sudo` for KVM, refuses another active
QEMU, checks that host CPU 3 and 4 belong to different physical cores, and
records hashes and three independent boot logs by default. vCPU 0 on host CPU
2 is the sidecar; vCPU 1 on CPU 3 sends; vCPU 2 on CPU 4 receives. A machine
with fewer than two worker vCPUs skips the test rather than running a
same-core substitute.

Every run warms up 64 notifications and records 1,024 one-at-a-time samples
with `LFENCE; RDTSC; LFENCE`. The sender waits until the receiver is running
and ready, so each sample has exactly one outstanding vector-6 notification.

| Stamp | Location |
|---|---|
| `t0` | sender CPL3, before the notification `syscall` |
| `t1` | sender CPL3, after that gate returns |
| `r0` | receiver R0, timestamp taken at notification C-handler entry |
| `c_end` | receiver R0, after return-frame validation but before assembly epilogue |
| `t2` | receiver CPL3, minimal dispatch after the common GPR-save prologue |
| `t3` | receiver CPL3, after the notification-return gate resumes interrupted code |
| `t4` | sender CPL3, after observing the receiver's completion flag |

`c_end → t2` includes probe recording, R0 GPR pops, `SWAPGS`, `IRETQ`, and
the CPL3 prologue. It is an **upper bound**, not the latency of `IRETQ` alone.
`t3 → t4` includes cross-core completion-flag visibility. The separately
reported `t1 → r0` is signed because the receiver can enter R0 before the
sender's gate returns. It is calculated per sample, not by subtracting two
independently computed quantiles. The empty send gate calls the selected
transport with an invalid destination and posts no IPI. Do not subtract independently
computed medians to claim a pure
hardware propagation latency.

`send-to-resume` is computed directly from each sample's `t0 → t3`; the
sender-observed `t0 → t4` remains a separate metric. The completion line also
records TSC frequency. This fixture still uses its protected bootstrap return
gate, not Linux's production local-return protocol: use the R3 end-to-end
test when measuring the real Linux handler/return path.

For comparison to bare-metal UINTR, use the same two physical cores, warmup,
sample count, serialized TSC stamps, one-outstanding protocol, and a receiver
stamp after a comparable save prologue. `SENDUIPI` does not need gFlux's
CPL3→R0 send gate or R0→CPL3 receiver transition, so report these stages
separately rather than calling the full gFlux result a hardware IPI latency.
Neither this benchmark nor the application signal benchmark establishes that
an entire VM has zero exits; check x2APIC ICR `0x830` and APIC trace events
for the tested run.
