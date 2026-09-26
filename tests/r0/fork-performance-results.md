# Native fork: copy cost and return-state lifetime

2026-09-25; follow-up to `249d80e24`, not yet committed. Compilation and tests
run only on ne5260m7-5418y, 16 build jobs, all CPU policies fixed at 2 GHz,
Turbo disabled. MPK-on; sidecar CPU2, Linux CPUs3/4/5, backend CPU0, 1 GiB.
No Flux module, host-kernel change, new R0 ABI or capacity increase.

## Final uninstrumented A/B

Three alternating blocks, two runs per variant per block, 128 forks per run.
Each guest run has a serial native-Linux control. Same benchmark ELF and
original host loader/libc on both sides. The parent pins itself to the first
worker CPU; its child inherits affinity. Timing covers libc fork through the
parent's return; wait/reap is outside it. This is not parallel-fork scaling,
fork+exec latency, or a fresh same-machine Flux measurement.

| Parent-return latency | Before | Final | Paired Linux |
| --- | ---: | ---: | ---: |
| Median | 99.406 us | 72.975 us | 27.096 us |
| p95 | 124.684 us | 89.632 us | 30.379 us |
| Largest observed sample | 10906.961 us | 280.597 us | 289.165 us |

Median and p95 are medians of per-run statistics (six guest runs per variant,
twelve Linux controls). Maximum is the largest raw sample across all runs;
768 forks per guest variant. No outliers were discarded. Measurements are
originally TSC ticks, converted at 2 GHz. Observed maxima are not worst-case
latency guarantees, and Linux's similar maximum does not imply equal tails.

The median improves **26.6%**, p95 **28.1%**. Final remains **2.69x Linux**.
Guest per-run medians are 190588–205978 ticks in the earlier first-stage
baseline, and 194900–200384 in the final baseline; final candidate medians
are 142012–160316 ticks. Use the final paired table, not mixed-round ratios.

The initial PTE-only candidate, in a separate six-run A/B, reduced median
199032 to 156863 ticks (21.2%) but retained millisecond outliers. Moving
return-state retirement earlier was then tested as an additional change;
the final table compares the original baseline with both changes combined.

## Follow-up: one online Linux CPU and controlled PTE-copy work

The preceding 72.975-us result used a pinned parent **inside a three-Linux-CPU
VM**, not a guest with only one online Linux CPU. Do not label it a strict
single-Linux-CPU result. A follow-up uses the exact frozen final kernel image
with two vCPUs (sidecar + one Linux CPU), versus four (sidecar + three).
Both still use the same SMP-configured kernel, not different UP/SMP builds.

The diagnostic fixture optionally creates N anonymous base pages, populates
each, then makes them read-only before timing. They remain mapped across the
128 forks. This varies page-table copying work without executing or rewriting
the added pages. The original Linux control remains the baseline; the padded
Linux workload is explanatory, **not** a replacement benchmark or a claim
of identical executable-map semantics.

Three runs per cell, same diagnostic ELF/loader/libc, 2 GHz and MPK-on. Median
parent-return latency in microseconds, medians of per-run medians:

| Added pages | gFlux, one Linux CPU | gFlux, three Linux CPUs | Paired Linux controls (one-CPU series) |
| ---: | ---: | ---: | ---: |
| 0 | 59.385 | 79.837 | 29.577 |
| 128 | 65.385 | 84.010 | 33.500 |
| 448 | 76.515 | 95.919 | 43.031 |
| 1024 | 98.999 | 117.718 | 59.718 |

Host affinity is already set before exec by the harness. A second control
also pins the guest **before exec creates the measured mm**, using a small
launcher, instead of relying only on the benchmark's post-exec affinity:

| Added pages | gFlux, one Linux CPU | gFlux, three Linux CPUs | Paired Linux controls (one-CPU series) |
| ---: | ---: | ---: | ---: |
| 0 | 60.036 | 78.331 | 29.176 |
| 448 | 77.860 | 90.765 | 43.517 |

The original and pre-exec control use diagnostic ELF SHA256
`0524bdcdd9f04dbf992b670c8c05bc8226f83b2b3459e7a44baaf30a6d155bf7`.
Its extra diagnostic code differs from the earlier clean timing fixture;
do not attribute 72.975 to 60.036 us to an implementation improvement.

Without added pages, gFlux reports 1848 KiB anonymous RSS versus Linux's
104 KiB. Adding 448 pages brings Linux to 1896 KiB, approximately the same
anonymous footprint and 24 VMAs, but its 43.517-us fork is still below the
one-Linux-CPU gFlux's 60.036 us. Additional page-copy work explains part of
the original gap, not all of it. The ~16.5-us residual is not a measured
exclusive R0 or R3 interval; map types and kernel implementations still differ.

The one-versus-three Linux CPU difference remains after pre-exec pinning.
This rules out treating late affinity as a sufficient explanation. It does
**not** identify how much comes from remote invalidations, RCU/workqueues,
per-CPU setup or other SMP effects. Nor is 60 us established as a hardware
floor. Next isolate current-version fixed context/runtime/return preparation
and mmap-copy work, rather than attributing everything to locks or page count.

Evidence: `fork-workload-control.q26i6a3w` (24 guest/host pairs) and
`fork-workload-control.2s8xy6qn` (12 pairs), alongside the earlier raw data.
Runner and pre-exec launcher are in the outer `evidence/mm-20260925/`
directory. No production kernel implementation changed for these controls.

## Non-fork controls: a remaining performance regression

Two three-block alternating series, six runs per variant in total, retain
the same clean images and runtime. Per-run medians aggregated in TSC ticks:

| Operation | Before | Final | Change |
| --- | ---: | ---: | ---: |
| Anonymous write fault | 4461 | 4496 | +0.8% |
| mprotect RO, 257 pages | 30447 | 32640 | +7.2% |
| mprotect RW, 257 pages | 37594 | 37735 | +0.4% |
| munmap, 4 MiB | 99147 | 99376 | +0.2% |

The initial three-run RO result was +12%; extending to six reduced it but
did not eliminate the observed slowdown. Separate two-run single-page lock
controls with independent-mm fillers also show lower throughput: one thread
425957 to 410085 operations/s, three independent mms 1273365 to 1233384.
Three shared-mm threads are essentially unchanged, 169568 to 169833. These
short controls do not establish a precise regression size, but they prevent
dismissing the difference solely as idle borrowed-mm target selection.

The cause has **not** been isolated. Code layout and the changed common PTE
publication path are candidates, not measured explanations. Do not advertise
this candidate as a universal MM improvement or a finished performance release.
Keep this regression visible while isolating the fork-only and common-path
changes in the next performance iteration.

## Why fork had more work than Linux

The diagnostic binary reports its own smaps before enabling counters. Host
and guest use identical diagnostic ELF/runtime bytes:

| Layout | gFlux | Linux |
| --- | ---: | ---: |
| VMAs | 24 | 23 |
| RSS | 2188 KiB | 1724 KiB |
| Anonymous RSS | 1844 KiB | 100 KiB |
| Executable RSS | 1756 KiB | 1260 KiB |
| Anonymous executable RSS | 1748 KiB | 0 KiB |

Rewrite's writable, exclusive snapshot admission makes executable pages
private anonymous backing. Linux's `vma_needs_copy()` cannot omit their PTEs
as it can for ordinary refaultable file mappings. The diagnostic counts
59136 fork PTE admissions across 128 forks: **462 per fork**. This is a
different, diagnostic binary from the clean timing fixture; do not claim
its exact footprint is the timing fixture's footprint.

Coarse probes put the pre-optimization fork mmap span near 116–122k ticks
per call on three runs, while rewrite-mutex waiting is only about 134–139
ticks. Thus this serial fork workload does not establish a rewrite-lock
contention bottleneck. Rewrite-record copying is much smaller than the mmap
span; it does not re-decode every instruction during fork.

Detailed per-PTE instrumentation roughly doubled the mmap span, so those
instrumented syscall times are **not** used in the performance table.
The probe reports cumulative totals/maxima and bounded `first_samples=128`
distributions per phase/CPU. PTE distributions cover only the first 128
admissions, not the full run. Nested phase intervals cannot be added.

## Changes and safety boundaries

### Reuse inherited admission and avoid unnecessary atomic publication

During the existing begin/end fork transaction, an ordinary read-only
App-key child PTE can reuse the parent's admission only at the same VA/PFN,
with identical attributes except hardware A/D bits. The source rewrite
mutex/mmap lock and generic copier's PTL protect that snapshot. Parent leaf
pointers are never cached across publications. Destination PT-slot ownership
checks remain. New PFNs, writable mappings, key changes, UFFD, XOL, huge or
special mappings and rewrite quarantine fall back to full admission.

For a non-present destination under the caller's PTL, initial PTE publication
uses WRITE_ONCE: there is no hardware A/D state to merge into the new entry.
Present replacements retain the CAS retry/A-D merge logic. This does not
remove shootdown completion or Linux's COW and mapping-lifetime rules.

### Retire App return storage at exit, not task_struct destruction

Previously the return operand page held mm_count and its R0 capability until
`arch_release_task_struct`, after task RCU destruction. Root allocation could
exhaust the unchanged 64-slot table and wait in the existing RCU/workqueue
reclaim fallback. Coarse probes directly recorded 18–20 million ticks in
root registration, and boot logs report `gflux root reclaim: recovered=1`.

The architecture now selects Linux's existing HAVE_EXIT_THREAD hook. Normal
do_exit has dropped mm_users and cannot return to App, so the hook invalidates
the current CPU return record and queues this task's return-storage release.
Failed-fork children are handled too; final task release remains idempotent.
Kernel IRQ/fault returns use the permanent per-CPU record, not the retired
App alias. Existing work still invalidates the alias and waits for completion
before freeing the page, then drops its mm_count. The exiting CPU retains
the normal CONFIG_MMU_LAZY_TLB_REFCOUNT reference to its borrowed active_mm
until switching away. No root is destroyed while an active user remains.

A regression retains children as zombies using waitid(WNOWAIT), postponing
all reaping. The PTE-only image reproducibly fails with **61 unreaped children**,
ENOMEM and `root reclaim: recovered=0`. The final image keeps **96 zombies**,
then reaps them and checks the parent's rewritten code. This is a resource
lifetime correction, not merely choosing a larger table or moving timing bounds.

## Validation

Final make check passes, including 82 R0 and 22 env tests, five diagnostic
link configurations, the existing 576-case protection matrix and the new
128-case inherited-admission bit matrix/special-state tests. Extracted
production publication tests check empty/swap stores, present-entry A/D
retention, a simulated A/D CAS retry, and replacement PFNs.

MPK-on/off SMP and MPK-on UP application smoke pass, including the existing
fault, signal, return-window, COW, shared-kernel and borrowed-mm tests. All
**16** fork/rewrite/permission/UFFD cases pass, including allocation-failure
injection and the new zombie-lifetime regression. All **17** syscall-work
cases pass on the final validation image. These are not a physical AMD test
or a complete Linux compatibility certification.

## Evidence and remaining work

Raw data: `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/fork-fast/`.
Final A/B: `fork-fast-ab-2ghz.ldAsMpgx`; PTE-only A/B:
`fork-fast-ab-2ghz.JrmsJ5e6`. Negative zombie control:
`gflux-fork-rewrite.o2slqdzt`; positive control: `gflux-fork-rewrite.nf9edvzv`.
Coarse phase logs: `fork-probe-before-{1,2,3}.log`; detailed/layout logs:
`fork-detail-before.log`, `fork-layout-host.log`.
Final regressions: `gflux-fork-rewrite.krdxvsfk`,
`gflux-syscall-work.tp7o84nq`, `make-check-fork-retire.log` and
`smoke-fork-retire-control-{mpk,off,up}.log`.
Non-fork controls: `fork-mm-control.5mL91R6V`, `fork-mm-control.3OL5GjpO`,
`gflux-mm-locks.mocvjn4b` (final) and `gflux-mm-locks.8zbq8uwq` (before).

Timing ISO SHA256:

- Before: `3a89f6b275567ab90faeb468edf3c152c95477dc16ff684a1ffd033b2a624755`.
- PTE only: `bfb682f5c743dfe51bfa835aa4acda9208155337cc2b61b5217eaab66395f51e`.
- Final: `f9770aeb906dd80d11e33dcfbee65fca06115da86a907b48efadb9fefba4180d`.

The remaining structural question is how to inherit immutable rewritten
execution backing without paying anonymous-page copy bookkeeping on every
fork. It cannot be solved by silently skipping PTE copies or restoring mutable
file-backed execution: private snapshots, writable aliases and instruction
admission still need a proof. Multi-parent fork throughput/scaling remains
unmeasured by this serial benchmark; no claim against historical Flux results
should mix different MPK policies, footprints or host configurations.
