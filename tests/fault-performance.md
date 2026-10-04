# Fault-path performance validation

The exception/return changes and compact kernel configuration reduce stock
LMbench file-pagefault latency by 14.0% and protection-fault latency by 30.2%
against the pinned pre-change image. All five stock cases improve. Protection
faults remain approximately 4.4% slower than the fresh Kata-NST reference;
file-pagefault ranking varies with the Kata boot samples.

## Controlled comparison

Each gFlux row uses five independent fresh VM launches. Kata uses two complete
five-launch series, retaining all ten samples per case. Values are medians.
The pre-change source is `e0f22c3eca4d4462244ebb779fa4197523757128` and the
isolated optimized source is `a26fb4d67`, reconstructed on the target from that
base and the frozen `metadata/optimized.patch`.

| Stock case | Unit | Pre-change gFlux | Optimized gFlux | Kata-NST, 10 runs | gFlux latency reduction |
| --- | --- | ---: | ---: | ---: | ---: |
| Simple syscall (`getppid`; case ID `getpid`) | ns | 97.7 | 92.0 | 125.85 | 5.8% |
| File pagefault (`lat_pagefault`) | ns | 314.7 | 270.6 | 290.15 | 14.0% |
| Protection fault (`lat_sig prot`) | ns | 1224.4 | 854.6 | 818.6 | 30.2% |
| Fork + exit (`lat_proc fork`) | us | 187.107 | 172.793 | 442.291 | 7.7% |
| Fork + exec (`lat_proc exec`) | us | 257.421 | 217.739 | 525.650 | 15.4% |

The optimized file-pagefault samples span 269.5–271.2 ns. Fresh Kata samples
span 237.3–301.6 ns; an earlier five-run Kata reference had a 239.0 ns median.
The fresh medians therefore do not establish consistent gFlux superiority.
Against that earlier fast reference, gFlux still has a 13.2% gap. Fresh
protection-fault ranges are 843.8–878.4 ns for gFlux and 797.3–825.9 ns for Kata.
No samples are removed, and the cause of the Kata variation is not established.

These are LMbench's reported metrics. In particular,
[`lat_sig.c`](https://github.com/intel/lmbench/blob/master/src/lat_sig.c)
subtracts signal-catching cost from its protection result, and
[`lat_pagefault.c`](https://github.com/intel/lmbench/blob/master/src/lat_pagefault.c)
subtracts mmap cost. They do not report an entire signal round trip or the
latency of one individual hardware trap. The custom state tests below are
correctness regressions, not replacement benchmark programs.

## Changes and preserved conditions

- Non-present user data faults retain live SIMD through integer-only MM work.
  Context switching saves the task's state before ownership changes; signal,
  fork and kernel-FPU paths retain their existing on-demand materialization.
  Instruction, PKU, reserved-bit, tracing, TF and pending-XOL cases remain eager.
- R3 queries R0's immutable CPU debug-register policy once. Only certified user
  returns without tracing, TF or pending XOL can omit RF in the private final
  return record. Signal ucontexts retain their original RF, target validation
  stays in place, and an unsupported policy query retains the full return.
- Ordinary data faults avoid generic siginfo/vector dispatch, redundant
  register zeroing and unnecessary XOL checks. Stable data permission rejection
  follows the VMA-lock behavior in
  [Linux v6.12 x86 fault handling](https://github.com/torvalds/linux/blob/v6.12/arch/x86/mm/fault.c).
  PKU, execution admission and rewrite conflicts retain the mmap-lock path.
- Selftest-only global fault accounting is excluded from production images.
  The build checks for accidental linkage. R0's production per-CPU observations
  remain available.
- Existing compact PIC support is enabled for the measured optimized image.
  The normalized config difference is exactly `GFLUX_COMPACT_CODE=n -> y`.
  The bounded image uses GOT references for zero-based per-CPU symbols;
  the linker enforces relative reach below 2 GiB. Modules retain large non-PIC
  code. SMP Kconfig defaults now select this option; existing explicit disabled
  configs must be updated to reproduce these results.
- Patch `0015-mm-filemap-rss-batching.patch` adapts
  [Linux v6.12 fault-around RSS batching](https://github.com/torvalds/linux/blob/v6.12/mm/filemap.c)
  to the v6.6 interface. It commits the exact mapped-page total before dropping
  the PTE lock. COW accounting, rmap, folio references and PTE admission remain
  unchanged. Pinned restoration checks derive the unpatched base in a
  disposable tree instead of changing the live source.

Exploratory three-run medians moved from 314.6/1199.9 ns (file/protection) to
303.8/1048.2 ns with lazy state plus RF return, 275.4/954.2 ns with compact PIC,
273.0/852.3 ns with the entry/permission changes, and 269.8/842.4 ns with RSS
batching. These sequential small samples identify promising changes; they do
not precisely isolate every contribution. In particular, the small RSS gain
should not be treated as a statistically established independent improvement.
A signal-frame batching candidate passed state checks but did not improve the
net LMbench metric and is excluded from the final code.

## Resource profile and evidence

All builds, guest runs and raw results live on the target `100.100.0.47`, under
NFS `/mnt/u/tiankaifu/flux-gr3-fault-latency-20261004` (called `ROOT` below).
The historical 125 LMbench and 105 memory-workload records remain separate.
The existing LMbench binaries and rootfs are unchanged.

The pinned outer budget is four vCPUs and 8 GiB for both systems. Host CPUs
2, 3, 4 and 5 retain min/max 2 GHz and turbo disabled. The benchmark runs on
physical CPU 3; the backend uses CPU 0. gFlux retains three R3 workers, one R0
sidecar and its existing low-RAM lease. Kata retains a two-vCPU, 2-GiB L2
running Linux 6.12.36 inside the stock Linux 6.7 L1. Guest topology and usable
RAM differ as recorded in the frozen profile and launch evidence. No build
runs concurrently with benchmark timing.

- `ROOT/results/final-base`: 25 pre-change stock results.
- `ROOT/results/final-optimized`: 25 isolated optimized stock results.
- `ROOT/results/final-kata` and `final-kata-repeat`: 50 fresh Kata results.
- `ROOT/metadata/final-summary.json` and `final-kata-combined.json`: medians,
  ranges and every retained sample.
- `ROOT/metadata/run-final.sh`, `run-final-kata.sh` and
  `run-final-kata-repeat.sh`: exact launch commands and environment.
- `ROOT/metadata/*-artifacts.sha256`, `*.config`, `optimized.patch` and
  `final-config-diff.json`: image, launcher, ELF, source and configuration pins.

## Integrated source and validation

Runtime source `78c041bbb9c2d2cc1967d127bac9065265dbd996` carries this fix on
top of `a25df3410`, preserving the later migration and execution-analysis
repairs. Their effects are separate from the controlled comparison above.

Five further fresh launches per case on this integrated source produced:

| Stock case | Unit | Integrated median | Sample range |
| --- | --- | ---: | ---: |
| Simple syscall (`getppid`) | ns | 91.6 | 91.0–92.3 |
| File pagefault | ns | 272.7 | 272.1–273.6 |
| Protection fault | ns | 843.3 | 822.3–848.1 |
| Fork + exit | us | 173.452 | 172.567–197.240 |
| Fork + exec | us | 218.909 | 217.565–220.652 |

All integrated medians remain below the pinned pre-change medians. The file
and protection reductions are 13.3% and 31.1%, respectively. Integrated
protection latency is 3.0% above the combined fresh Kata median. The file
gap versus the earlier fast Kata reference is 14.1%; the fresh Kata
distribution still crosses the integrated gFlux results. Integrated raw
records are in `ROOT/results/integrated` (25 results), with source/config
and binary pins in `ROOT/metadata/integrated*`.

Both the isolated and integrated `make check` passed, including 23 launcher
tests, 91 R0 library tests, 14 patch-transaction tests, feature-isolation builds,
ABI checks and actual C-helper regressions. Integrated checks also include the
migration-PTE and execution-analysis-cache regressions.

The production and separate `CONFIG_GFLUX_SELFTEST=y` integrated images passed
the real guest `native-fault-state` and `native-xol-xstate` programs. Coverage
includes cold data faults, COW copy/reuse, mapped-file RSS growth and unmap,
SIMD/MXCSR across faults and hundreds of thousands of voluntary switches,
SA_SIGINFO, alternate stack, nested signals, queued information, TF across a
cold fault, rejected FP frames and rejected noncanonical returns. XOL covers
eight state round trips and seven rejected malformed/unprivileged instructions.
The selftest boot also passed rewrite/GUP admission, PCID, Linux/kernel/lazy
SMP TLB invalidation, direct sleeping faults and final page-table reclamation.
Evidence is in `ROOT/regressions/{integrated,selftest}-final-*` and
`ROOT/metadata/{final-make-check-v2,integrated-make-check}.log`.
