# R0 diagnostic consolidation, 2026-09-25

The preceding performance work was committed as `017178fdd`
(`perf(gflux): streamline cross-core wakeups and preserve kernel translations`).
This subsequent refactor is not part of that checkpoint.

## Ownership and supported measurements

- `gflux-r0/src/selftest/`: bootstrap coordination, private SMP/TLB checks,
  control ABI, test-owned per-CPU observations, and compiled CPL3 fixtures.
- `gflux-r0/src/perf/`: the single `ipi-bench` implementation, optional IPI
  and exception phase probes, serialized timestamps and shared statistics.
- Outer `tests/`: runners, host/ABI tests and evidence; no Rust or assembly
  benchmark implementation is imported from outside the R0 crate.

`smp.rs` shrank from 2406 to 1778 lines. Runtime `LocalState` no longer embeds
fault statistics or optional probe buffers; `PerCpuState` no longer embeds
boot observations. Cross-CPU publication and cacheline isolation are retained.
The old unconditional IPI-entry boot counter is gone from the Linux hot path.
The raw benchmark, its dedicated IDT gate and the old startup timing loop are
removed. Their sources remain recoverable from the checkpoint; historical raw
timings are not reinterpreted as measurements of the new benchmark.

The `ipi-bench` C payload and assembly calls are compiled out completely when
disabled; there are no empty benchmark C stubs in the default image. The
startup correctness fixture remains required for parked-worker/Linux handoff.
White-box Rust checks keep child-module visibility, avoiding new public access
to production SMP/TLB internals merely for tests.

## Validation on 5418

No local compilation, no 225H experiment, no Flux kmod and no host tuning.

- `make check` passed, including 79 Rust library tests (three new statistics
  tests), the existing R3 ABI checks and patch-series validation.
- Independent clippy checks passed for all three diagnostic features.
- The linked-image matrix passed for default, `ipi-bench`, `ipi-path-probe`,
  `exception-probe`, and all three combined. Symbol checks verified disabled
  benchmark payload/probe storage is absent, including retired raw symbols.
- MPK-on SMP, MPK-off SMP, and UP application/fault/signal/JIT/fork/MM/SMP
  regressions passed as applicable. The combined-feature MPK-on runtime
  regression also passed; its timings are not clean performance evidence.
- The single IPI benchmark completed three independent boots, each with 64
  warmups and 1024 samples, pinned to physical sender CPU4 and receiver CPU5;
  sidecar CPU20, other worker CPU21 and QEMU backend CPU0.

Final benchmark evidence: `gflux-ipi.C6euaoOZ/`. Median-of-run medians:

| Stage | Invariant TSC ticks |
| --- | ---: |
| Empty rejected notification syscall | 368 |
| Send to receiver R0 C entry | 3196 |
| Send to receiver resuming (`t0` to `t3`) | 5322 |
| Sender observes completion (`t0` to `t4`) | 5704 |

Per-run send-to-resume medians: 5322 / 5334 / 5312. This is the freestanding
CPL3 fixture with its protected bootstrap return gate, **not** Linux's full
handler/local-return path, and is not a before/after performance claim.
`t0` to `t3` is computed per sample, not by adding phase medians. Timestamp
locations and ordering instructions were retained; quantile code preserves
the input arrays so phase pairing is not destroyed by sorting.

Raw logs are archived under the local evidence root
`/home/oslab/flux-gr3/evidence/ipi-schbench-20260925.iqVqN7WW/perf-cleanup/`.
Images remain in `/tmp/gflux-build.pJfdnPJQ/build/perf-cleanup/` on 5418.
Default output is restored without diagnostic features after the matrix.
