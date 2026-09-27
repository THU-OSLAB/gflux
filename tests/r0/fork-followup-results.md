# Single-worker fork follow-up after the split checkpoint

2026-09-26. Checkpoint commits: `3c0842e06` (fork/return lifetime and sealed
images), `1d3d69f74` (optional compact PIC), `92c99ad41` (syscall dispatch),
`8f5fb5876` (ELF patch-density diagnostics). B/zpoline remains the default;
the sealed execution-image prototype is not expanded to ordinary ELF files.

All builds and VMs run on ne5260m7-5418y, up to 16 build jobs, fixed 2 GHz and
Turbo disabled. Timing is serial with no compilation: MPK-on, compact code,
sidecar CPU2, **one Linux worker** CPU3, backend CPU0, 1 GiB. Probes/selftests/
execution-image conversion are off in timing images. The original loader/libc
and identical benchmark ELF bytes are used before/after.

## Rejected: inherit the runtime header's VMA descriptor

An experiment removed VM_DONTCOPY from the protected runtime header VMA,
letting generic fork inherit the descriptor while still allocating and
prefaulting a new child header page before publication. It checked the
descriptor identity and actual GUP page, and all 16 fork regressions passed.
No mutable return targets were shared and no work was intentionally deferred
to first child execution.

Three alternating blocks, six runs per variant, 128 ordinary forks per run:
parent-return median **51.877 -> 51.828 us** (~0.1%); per-run p95 medians
**84.350 -> 86.151 us**. A separate complete-lifetime fixture with one added
code page and zero child code-page calls measured parent **57.743 -> 57.096 us**,
child entry **94.719 -> 94.598 us**, total fork/exit/wait **163.481 -> 162.440 us**.
Those intervals overlap and must not be summed or mixed with the ordinary
fixture. Each full-lifetime variant has six runs of 64 forks.

The benefit was too small to justify new mapping-lifetime complexity. The
runtime implementation was restored exactly to the checkpoint. Frozen images
and evidence remain; this experiment is **not** a retained optimization.
Evidence: outer `evidence/mm-20260925/ne5260/fork-header/`, series
`fork-header-ab.pYfWakAW`; regression `gflux-fork-rewrite.8pcdhjiw` on 5418Y.

## Candidate: use the fork copier's already-locked source PTE

The generic copier already has the source leaf and both PTLs at final
publication. Existing gFlux admission walks the source PGD/PUD/PMD again for
each inherited PTE. A small maintained Linux patch exposes that source pointer
at this exact point. Other architectures default to the original set_pte_at;
COW, rmap/reference accounting, UFFD and TLB completion are unchanged.

The gFlux hook checks the active fork source, quarantine state, destination
PT-slot ownership/address, and the existing same-VA/PFN/permission predicate.
Source ownership and VA are supplied by the trusted generic copier's locked
walk, the same provenance used by its COW/rmap operations. Only hardware A/D
differences are tolerated. It uses the pointer
for that one publication only: no cached source PTE, new lock or R0 ABI.
Writable/shared/special/nonmatching entries retain full admission. The pinned
page-copy branch and nonpresent copier still use the original publication path.

The generic change is independently tracked as
`patches/linux/0004-mm-copy-pte-source-hook.patch`. The four-patch transaction
check and remote make check pass. The existing inherited-admission bit matrix
and empty/present PTE publication tests are retained. All 16 fork regressions
pass on `fork-source-validation.iso`, including failure injection, UFFD,
concurrent rewriting and 96 unreaped children (`gflux-fork-rewrite.y_9me1yz`).

The first version additionally repeated a source-slot ownership lookup. It
measured 51.781 -> 52.218 us and was not a speedup. The revised hook removes
that duplicate query, relying on the explicit locked-source contract above;
it does not remove the PFN/permission comparison or destination validation.

## Final candidate measurements and limits

Three alternating blocks, six runs/768 ordinary forks per variant. Medians
of per-run statistics, microseconds:

| Ordinary parent-return fixture | Before | Source-PTE hook |
| --- | ---: | ---: |
| Median | 51.733 | 50.264 |
| p95 | 87.530 | 81.788 |

Parent return improves about **2.8%**. Candidate per-run medians span
50.117–50.362 us; baseline spans 50.643–51.874 us. No samples were discarded.
This is an incremental parent-return improvement, not removal of anonymous
execution-page copy work and not a demonstrated complete-lifetime speedup.

The separate one-code-page, zero-child-work fixture was extended to twelve
runs/768 forks per variant after the first six total-lifetime results changed
direction. Aggregated per-run medians:

| Complete-lifetime fixture interval | Before | Source-PTE hook |
| --- | ---: | ---: |
| Parent return | 57.526 | 56.941 |
| Child first return | 94.766 | 93.848 |
| Fork through child exit and parent wait | 162.434 | 161.890 |

The total change is only ~0.3%, not a convincing end-to-end gain. The first
six-run total was 159.928 -> 162.154 us; the next six were 163.555 -> 161.409.
Keep that variation visible rather than selecting the favorable block. No
child initialization or reclamation work was deferred by this optimization.

Six-run PF/MM controls, medians of per-run medians in TSC ticks:

| Operation | Before | Source-PTE hook |
| --- | ---: | ---: |
| Anonymous write fault | 4260 | 4238 |
| Warm write | 78 | 78 |
| mprotect RO, 257 pages | 20089 | 19935 |
| mprotect RW, 257 pages | 30173 | 30158 |
| munmap, 4 MiB | 76684 | 77242 |

These small changes do not establish a general MM improvement or resolve the
older common-path regression recorded in fork-performance-results.md.

The final candidate passes all **16 fork** and **17 syscall-work** cases,
including MPK isolation, failure cleanup, UFFD, ptrace/seccomp/restarts and
zombie lifetime. Remote make check passed, including the four-patch transaction
and PTE predicate/publication tests. No physical AMD or non-gFlux architecture
execution is claimed. The default generic hook is textually the old set_pte_at.

## Final candidate evidence

Outer `evidence/mm-20260925/ne5260/fork-source/` contains:

- `fork-source-v3-ab.V6838z2H`: ordinary fork A/B and the first complete-lifetime series.
- `fork-source-v3-controls.tbmCyh6q`: initial PF/MM controls.
- `fork-source-v3-mm-extra.WloSn5Pb`: extended PF/MM controls.
- Twelve complete-lifetime result directories, with exact fixture ELF/source
  and image hashes in their metadata.
- Functional suites `gflux-fork-rewrite.7sep7j33` and
  `gflux-syscall-work.sye2elxj`.

The outer runner `run-fork-header-ab.sh` accepts the candidate image stem and
series prefix; default arguments preserve the earlier rejected experiment.
An attempted v2 build ran after a failed source upload; its measurements are
not used. For v3 the local and remote MM implementation SHA256 were explicitly
matched before building:
`a9af502d069fe50923a49721b29d6c365c0b441c6fdaa7de715f8c010e523a33`.

- Timing ISO: `fdaa8407aefe96e684e0c8ad2eab7fedb1cb8ece5000c2042e2211a90b0dcc87`.
- Validation ISO: `e46666d295394872c3b07c6731ea1b57212a66219542a2799b2890df62286118`.

This report records the source-PTE follow-up to the four checkpoint commits.
Subsequent runtime/operand-storage work is recorded in
[return-storage-results.md](return-storage-results.md).

## Current-image anonymous-footprint control

A fresh diagnostic run uses the same final v3 kernel, one Linux worker, the
same diagnostic ELF and original host runtime in guest/host, and pre-exec CPU
pinning. Three runs of 128 forks per cell; both systems optionally populate
448 read-only anonymous base pages before timing. No MM/PTE probe is enabled.

| System/workload | Anonymous RSS | Median parent return |
| --- | ---: | ---: |
| Linux, no added pages | 104–108 KiB | 29.356 us |
| Linux, +448 pages | 1896 KiB | 43.745 us |
| gFlux, no added pages | 1848 KiB | 54.767 us |
| gFlux, +448 pages | 3640 KiB | 69.700 us |

Adding these pages costs Linux 14.389 us and gFlux 14.933 us. The similar
two-point increments support excess page-table work as a major explanation;
they are not a full scaling fit. Linux's padded footprint is close, not
identical: VMA types, exact resident page count, kernels and housekeeping
behavior still differ. Padded Linux is an explanatory control, not the native
baseline. Its added cost is about 57% of the original 25.411-us gap, but that
percentage is not an exclusive causal R0/R3 profile. The remaining ~11.022 us
has not been fully attributed. In particular it must not all be assigned to R0.

This diagnostic ELF differs from the clean fixture used for the 50.264-us
result; do not label 50.264 -> 54.767 us a regression. Raw logs and smaps:
outer `evidence/mm-20260925/ne5260/fork-attribution/fork-workload-control.b6txpthg`.
The runner now accepts explicit image, vCPU count and repetition arguments,
preserving its historical defaults.

### Subsequent fixed-cost work

`gflux_return_operands()` stores 17 u64 values (136 bytes) per task, while
`alloc_return()` allocates a complete 4-KiB page for them. In a fresh mm,
`return_pte()` additionally allocates three page-table pages in the separate
return-address hole. Thus the normal first-task path allocates/clears 16 KiB
for this operand mapping, apart from the runtime header and ordinary Linux
fork allocations. Retirement also clears/fences the alias; directory teardown
walks and frees these additional tables. This is a structural fixed cost, not
evidence that it alone explains the residual 11 us.

At this checkpoint the private runtime header uses 1088 bytes of a 4096-byte
page (including 16 cacheline-sized return-IP slots). The subsequent design is to
place a small number of per-task operand slots in its unused tail, retaining
the current separate mapping for overflow. This could eliminate four pages
and an alias teardown from the ordinary single-thread fork path without
changing ELF backing or switching away from B. Its implementation, lifecycle
checks and validation are in the return-storage report. No shared cross-mm
or global per-CPU operand page is introduced.
