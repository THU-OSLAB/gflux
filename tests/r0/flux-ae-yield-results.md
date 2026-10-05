# Current gFlux: Flux AE yield microbenchmarks

2026-10-05. All ten fresh-VM samples passed on target `100.100.0.47`.
The original benchmark ELFs were reused without source changes or rebuilding.
Subsequent optimization work and the user-selected UP acceptance profile are
tracked in [yield-optimization-progress.md](yield-optimization-progress.md).

## Results

Each reported sample is the original program's mean RDTSC ticks/op, labelled
`cycles/op`; the aggregate below is the median of five independent samples.

| Benchmark | Command / iterations | Median cycles/op | Min–max cycles/op |
| --- | --- | ---: | ---: |
| Thread yield | `bench yield`, `BENCH_ROUNDS=1000000` | 2659.75 | 2657.65–2670.74 |
| Process yield | `bench_multiproc yield 4 5000` | 5820.79 | 5719.58–5868.44 |

| Run | Thread yield | Process yield |
| --- | ---: | ---: |
| 1 | 2657.65 | 5868.44 |
| 2 | 2659.45 | 5820.79 |
| 3 | 2659.75 | 5752.66 |
| 4 | 2662.44 | 5841.69 |
| 5 | 2670.74 | 5719.58 |

The guest boot calibrates its TSC to approximately 2.0 GHz, so these medians
correspond to approximately **1.33 us/op** and **2.91 us/op**. Per-sample TSC
frequencies and conversions are retained separately from the raw results.

`bench yield` creates two worker threads, each yielding 500,000 times, while
the parent yields until both finish. It divides elapsed ticks by 1,000,000
worker yields. The process variant creates four children, each yielding 5,000
times, while the parent also yields; its denominator is 20,000 child yields.
Startup precedes the respective timed interval, but parent activity and the
syscall/scheduler/return paths are included. Different participant counts and
denominators prevent treating their difference as pure address-space-switch
cost. The original unfenced RDTSC timing is preserved.

## Current runtime and source pins

Runtime source: `78c041bbb9c2d2cc1967d127bac9065265dbd996`; workspace HEAD at
launch: `0cfdd2943982899a6089327ca0ace4d298d1e0ed`. This is the integrated
fault-latency implementation, including conditional XSAVE in `__switch_to`.
The ISO SHA-256 is
`e8c303a7998423f91784e7383beef94eb3956ba8c897bc602252dce66adf013d`.

The existing production SMP/MPK/compact-PIC image is unchanged: four outer
vCPUs, 8 GiB, one R0 sidecar, three R3 workers, and the existing approximately
1.875-GiB R3 RAM lease. External `taskset -c 0` gives the benchmark and all
descendants one R3 worker, on physical CPU 3. The outer vCPUs use host CPUs
2–5 and the backend uses CPU 0. CPU min/max limits remain 2 GHz with turbo
disabled. Kernel selftests and MM timing probes are off. Runs alternate the
two case orders, and every case/repetition launches a fresh VM.

The source reference is Flux AE commit
`4d7a5a7e28b570356286b4601665f44618ef766d`; both benchmark sources are clean.
The ELFs exactly match those used by the earlier Table 5 harness:

- `bench`: SHA-256 `337d5b0738721c5a3b1eea959aab1d36541f8cf0e4344589995f7e2ff6acbc98`.
- `bench_multiproc`: SHA-256 `807ba8826f388c6ab01b475849aed67c289a5d8ec517ec36403a60acd412b35a`.

The current SMP profile differs from the historical UP/PREEMPT_NONE/HZ100
Table 5 image and its earlier measurement host. These results are current
gFlux measurements using Flux's benchmark programs, not a new Flux-kmod run
or an isolated before/after estimate of XSAVE overhead.

## Evidence and reproduction

All output is on target NFS at
`/mnt/u/tiankaifu/flux-gr3-yield-20261005/`:

- `payload/`: unchanged sources, benchmark ELFs and reference Makefile.
- `metadata/measurement.json`: profile, host frequency, image/launcher/config
  and benchmark hashes.
- `metadata/run.sh`, `run-yield.py`, `bench-table5.reference.py`: reproduction
  command and launcher, reusing the existing harness's case definitions and
  process cleanup helpers.
- `results/`: all ten OCI configurations, launch commands, stdout/stderr,
  boot logs and result records.
- `results.json`, `summary.json`: all samples and five-run medians/ranges.
- `metadata/calibrated-samples.json`, `results-manifest.json`, `SHA256SUMS`:
  derived TSC conversions and evidence integrity.

All ten application exits are zero; boot logs contain no panic or BUG marker.
No benchmark VM remains after collection. Raw results are immutable; use a
new output directory for another run.
