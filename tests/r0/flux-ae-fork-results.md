# Flux AE fork microbenchmark: current gFlux and native Linux

2026-09-26. Use the AE-owned Table-5 source as the primary fork measurement;
retain the earlier native-fork-path fixture for diagnostics/distributions,
not as an interchangeable statistic.

## Exact source and timing contract

Reference: `/home/tiankaifu/flux-sosp26-ae/benchmarks/microbench/c/bench_multiproc.c`,
AE commit `4d7a5a7e28b570356286b4601665f44618ef766d`; this file is clean in
the reference worktree. Source SHA256:
`2beeddf4f5fb2e074cabf4b5bf3835df9c95e874187e848849dc6c84af2e8467`.

The source was copied unchanged into a separate home-directory experiment
directory and rebuilt on 5418Y with the reference Makefile's flags:
`cc -Wall -g -O3 bench_multiproc.c -o bench_multiproc`. The reference repository
was not modified and its runtime/build scripts were not executed.

Command: `bench_multiproc fork 1 2000`.

The benchmark creates one worker before measurement. Each worker times the
parent-side fork call (including the following success/child branches); a
child immediately exits, and the parent waits **outside** the timed interval.
The final RESULT is the sum of ticks divided by workers × iterations, i.e.
**mean cycles/op**, not median/p95 and not fork+exit+wait latency. The original
unfenced RDTSC implementation is retained, with its ordering limitation;
no timing fences or warmup policy were silently added.

## Configuration and result

ne5260m7-5418y, fixed 2 GHz min=max and Turbo disabled. One Linux guest worker
on host CPU3, mandatory sidecar on CPU2, backend CPU0, 1 GiB. Native Linux
benchmark and descendants are externally pinned to host CPU3. gFlux is MPK-on,
B/zpoline, compact code, final source-PTE candidate. No probes or execution-image
conversion. Both systems use the exact same newly built benchmark ELF and the
same original host loader/libc bytes, with LD_BIND_NOW=1. All compilation
completed before timing. Three serial pairs, reversing host/guest order.

| Run | gFlux mean cycles/op | Linux mean cycles/op |
| --- | ---: | ---: |
| 1 | 115013.73 | 59875.78 |
| 2 | 114335.10 | 59785.64 |
| 3 | 114785.03 | 61104.76 |
| Equal-weight aggregate, 6000 forks/system | **114711.29** | **60255.39** |
| Aggregate at 2 GHz | **57.36 us** | **30.13 us** |

Current gFlux is **1.90x Linux** under this reference benchmark. The gap remains
with the AE source; it cannot be dismissed as an artifact of the custom
diagnostic fixture. Do not compare these means directly with the earlier
50.264-us gFlux median from a different benchmark executable and sample count.
The archived guest boot logs contain no root/PT-reserve reclaim or panic
messages for these three runs; this does not bound uninstrumented tails.

The AE Flux runtime script defaults to MPK-off and loads its module. It was
**not run** here. This result is gFlux versus native Linux using Flux's benchmark
source, not a new Flux-kmod runtime result or a matched comparison with historical
MPK-off Flux numbers. Four-worker/four-core results are a separate experiment.

## Evidence / reproduction

Outer runner: `evidence/mm-20260925/run-ae-fork.py` (5418Y only).
Raw logs, original source/Makefile, exact ELF, OCI configuration and hashes:
`evidence/mm-20260925/ne5260/ae-fork/ae-fork-1w1c.2044l7uc/`.

- Benchmark ELF: `b4dc1e1331b0c8383c45ae03b3ade1e625b4f11698d041c4e543a1a43a7a911d`.
- gFlux ISO: `fdaa8407aefe96e684e0c8ad2eab7fedb1cb8ece5000c2042e2211a90b0dcc87`.
- Loader/libc hashes are recorded in metadata.json.
