# R0 performance instrumentation

There is one R0 IPI benchmark. All three features below are opt-in:

- `ipi-bench` (`ipi.rs` + `tests/monitor/perf/ipi.c`): pinned CPL3 sender to a different CPL3 CPU, with paired
  send/receive timestamps and an empty notification syscall measurement. It uses
  the same syscall number, dispatcher and permission checks as production R3.
- `ipi-path-probe` (`ipi_path.rs`): receiver-local phase samples for real Linux
  reschedule IPIs, not a second sender/receiver benchmark.
- `exception-probe` (`exception.rs`): phase samples for exception delegation.

`clock.rs` owns serialized timestamps; `stats.rs` owns quantiles and bounded
phase deltas. Outputs use invariant **TSC ticks**, not frequency-scaled core
cycles. Quantiles preserve original sample pairing; do not add phase medians.
Each optional receiver probe owns its CPU-local storage. No probe fields live
in the SMP runtime's `LocalState` or `InstanceCpuState`.

Rust correctness checks for IPI delivery, masking and pending notifications
live in `boot_tests.rs`. Their C/assembly fixtures are in `tests/monitor/bootstrap/`.

Ordinary builds omit the IPI C payload, assembly benchmark calls, sample
arrays and entry/exit timing hooks entirely. Bootstrap correctness fixtures
remain, including their fault-latency summary. They are not an optional perf
feature: the parked CPL3 context also participates in Linux CPU handoff.

The path probes print one summary per CPU when their buffers fill, inside the
diagnostic handler. Do not enable them for clean end-to-end latency runs:
their sampling and summary output perturb that run. Use `ipi-bench` alone.

Build and measure on the 5418 host. Keep timing runs separate from builds. The
cross-core harness remains at `tests/bench/bench-ipi.sh`; the compiled C payload lives in `tests/monitor/perf/`.
See the workspace-level `../docs/benchmarks/ipi.md` for pinning and timestamp definitions. The separate
`tests/bench/bench-r3-ipi.sh` exercises the full Linux IRQ path, while schbench covers
scheduler wakeup; neither is another R0-only IPI benchmark.

`make check` runs `tests/unit/check-monitor-perf.sh`: it links the default build, each
individual feature and their combination, checks benchmark/probe symbols are
present only when enabled, then restores the ordinary binary. Pure statistics
tests run with the host-side R0 library tests. Linking matters here: Rust-only
checks cannot detect every missing assembly/C feature guard.
