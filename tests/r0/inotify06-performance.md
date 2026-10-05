# Inotify06 recovery: SMP performance acceptance

2026-10-06. All 130 declared launches pass with no observed recovery warning,
panic or profile mismatch. The largest positive change in per-case medians
is 1.46%. There is a small repeatable thread-yield cost; this is not a
zero-overhead claim. Results satisfy the user's condition to commit when
performance is not noticeably slower. No numeric threshold was supplied.

## Matched reference profile

Reference: Codex chat `01a0f2d0-79aa-7361-8c89-c2924c91acde` and
[smp-yield-optimization.md](smp-yield-optimization.md). Runs use the same
ne5260m7-5418y target, four outer vCPUs, three online R3 workers, 8-GiB outer
RAM and the same 2,013,130,752-byte Linux RAM lease. Benchmark descendants
inherit guest CPU0 on host CPU3. R0 uses CPU2, other workers use CPUs4/5,
and the backend and host harness use CPU0. PREEMPT_NONE/HZ100/noautogroup,
MPK, automatic glibc rseq and full FPU/signal/concurrency work are retained.

Relevant host policies are fixed at 2 GHz with turbo disabled during timing.
Saved frequency/turbo settings are restored afterward. No perf sampling,
concurrent benchmark VM or overlapping kernel build is used. Kernel selftests
and MM timing probes are disabled in both production images.

The baseline is the frozen final smp-rseq-owned-v2 reference image. All 383
maintained runtime, architecture, patch and build files checked against that
source match the current ba9a79bd5 baseline. The candidate builds from a fresh
archive of that exact commit plus the four maintained recovery files. Its
kernel configuration matches the baseline byte for byte; R0 and the launcher
are identical. Original benchmark ELFs, rootfs, loader/libc, SeaBIOS and QEMU
wrapper are reused. No benchmark program is rewritten for timing.

## Results

Five repetitions per image and case use fresh VMs. Each pair measures the same
case consecutively, with AB order on odd repetitions and BA on even ones. Case
order rotates. All eight microbenchmark cases supported by the reference
Table-5 harness and all five stock LMbench cases are included. Original
iteration budgets, timing implementations and LMbench -N/-W arguments remain.
Values below are medians of the original reported metrics. Positive means
slower. Raw samples, ranges and every paired ratio remain in the evidence.

| Benchmark | Baseline median | Recovery median | Change | Unit |
| --- | ---: | ---: | ---: | --- |
| flux / Thread yield | 1192.55 | 1201.71 | +0.77% | cycles/op |
| flux / gettid | 174.00 | 174.55 | +0.32% | cycles/op |
| flux / getpid | 172.93 | 172.39 | -0.31% | cycles/op |
| flux / usleep | 209708.21 | 209708.97 | +0.00% | cycles/op |
| flux / Condition variable | 2926.95 | 2871.97 | -1.88% | cycles/op |
| flux / Thread creation | 35791.56 | 35522.51 | -0.75% | cycles/op |
| flux / Process yield | 4437.27 | 4438.97 | +0.04% | cycles/op |
| flux / Fork, one worker | 99611.90 | 100139.23 | +0.53% | cycles/op |
| lmbench / Simple syscall (getppid) | 86.10 | 85.70 | -0.46% | ns |
| lmbench / File page fault | 267.80 | 271.70 | +1.46% | ns |
| lmbench / Protection fault | 799.90 | 781.70 | -2.28% | ns |
| lmbench / Fork + exit | 176700.00 | 177062.50 | +0.21% | ns |
| lmbench / Fork + exec | 219538.50 | 218769.20 | -0.35% | ns |

Thread-yield pairs increase by 0.50-2.59%, with a median-of-pairs increase of
about 0.80%; the median metrics increase by 0.77%. This small ordinary-return
cost is reported. Process-yield medians differ by 0.04%. File-fault medians
increase by 1.46%, with both negative and positive paired differences.
Protection-fault medians are lower, but sample variation and five repetitions
do not establish an improvement.

All samples are retained. The second gettid pair has a 7.41% slowdown, while
its five-sample median metric changes by 0.32%; it is not silently filtered.
Condition-variable and fork samples also vary across pairs. No sustained
large regression is observed in the measured distributions.

## Recovery observation and limits

Each fresh VM is checked for recovery warnings. Recovered runs would be
labelled separately, without being discarded. Rate-limited warning counts
would be lower bounds. No recovery warning appears in any of the 130 launches.
This measures the ordinary path on the reference Xeon host; it does not
quantify recovery latency/tails on the Core Ultra platform that produced the
original fault. The platform cause remains unresolved.

Functional recovery evidence is separate: 32 original inotify06 runs pass on
that platform, with five runs actually recovering and at least 29 logged
recoveries. See [inotify06-recovery.md](inotify06-recovery.md).

## Evidence and reproduction

Remote experiment: /mnt/u/tiankaifu/flux-gr3-inotify-perf-20261006/ on
100.100.0.47. Frozen images are in images/, source/build provenance and
original payloads in metadata/, source/ and payload/.
metadata/run-performance.py records the full declared order, environment,
resource checks and cleanup. Build/VM startup elapsed time is not used as a
performance metric; launch wall time is metadata only.

Complete local evidence is in the sibling artifact repository at
results/inotify06-performance-20261006/: all 130 configurations, commands,
stdout/stderr, boot logs and result records. measurements/summary.json includes
raw samples and paired ratios. measurements/metadata/audit.json verifies
worker counts, RAM, affinity, rseq settings, original ELF hashes and exits.
metadata/artifacts.sha256 pins the images, R0, launcher and configurations;
environment-audit.json records runtime and benchmark dependency hashes.
Cleanup confirms no remaining KVM users and restoration of saved host settings.
No full LTP batch is started or resumed.
