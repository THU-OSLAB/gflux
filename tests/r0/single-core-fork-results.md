# Single-Linux-CPU fork: phase attribution and code generation

2026-09-25, ne5260m7-5418y, 2 GHz min=max, Turbo off. MPK-on, SMP kernel
with two vCPUs: sidecar on physical CPU2 and the **only Linux worker** on
physical CPU3; backend CPU0. No local compilation, Flux module, new R0 ABI,
or changes to the multi-core shootdown protocol.

## Coarse attribution before this iteration

Current rewrite-record sharing and early return-state retirement included;
immutable execution-image conversion disabled. Diagnostic fixture reports
24 VMAs, 2188 KiB RSS, 1844 KiB anonymous RSS, 1748 KiB anonymous executable
RSS. Ordinary loader/libc mappings still require anonymous PTE copying.

One diagnostic run, 128 forks; TSC ticks at 2 GHz:

| Interval | Median ticks | Microseconds |
| --- | ---: | ---: |
| Parent fork return | 120700 | 60.350 |
| Fork mmap transaction | 68716 | 34.358 |
| Rewrite mutex wait | 112 | 0.056 |
| Uaccess state initialization | 1940 | 0.970 |
| Root registration round trip | 2854 | 1.427 |
| Rewrite record inheritance | 530 | 0.265 |
| Return-state allocation, including runtime | 13292 | 6.646 |
| Runtime preparation, nested in return allocation | 9642 | 4.821 |

Intervals overlap, include instrumentation, and are **not additive exclusive
R0/R3 profiles**. In particular, root registration is only one R0 operation;
this table does not bound total R0 execution. No per-PTE samples were enabled.
`CONFIG_GFLUX_MM_PROBE_PTE` now independently enables those expensive nested
samples; both probe options stay off for clean performance comparisons.

An initial hypothesis that fork needlessly performs a write-protect CAS for
each already-read-only parent PTE was rejected: `copy_present_pte()` already
checks `pte_write()` before calling `ptep_set_wrprotect()`. The attempted
helper change was withdrawn; it is not part of the performance candidate.

## Code-generation experiment

Existing large PIC generates GOT-base setup, long address materialization and
indirect calls even for many image-local functions. The candidate
`CONFIG_GFLUX_COMPACT_CODE` uses small PIC for the bounded native image.
Linux's existing `ARCH_NEEDS_WEAK_PER_CPU` mechanism forces zero-based SMP
per-CPU symbols through the GOT, including file-local definitions; the generic
scope/uniqueness checks remain active. Linker relaxation remains disabled.
An image-span assertion bounds PC-relative reach. The image base, per-CPU VMA,
MPK policy, R0 binary and non-PIC large-model module policy are unchanged.

This option remains default-off. Clean A/B completed with six runs of 128
forks per variant: median parent return 54.491 -> 51.859 us, median per-run
p95 97.597 -> 87.306 us; twelve paired Linux controls have median 27.003 us.
The clean fixture differs from the diagnostic fixture above; do not treat
60.350 -> 51.859 us as the measured optimization benefit. The A/B benefit is
about 4.8%, including code-layout effects, not isolated indirect-call latency.

The native image's `size` text total changes from 10,373,092 to 8,176,148
bytes. MPK-on SMP passes all 16 fork/rewrite cases and 17 syscall-work cases,
plus remote make check. Compact-code MPK-off/UP and physical AMD execution
were not validated in this iteration; the option is not promoted to default.

Evidence: outer `evidence/mm-20260925/ne5260/single-core/`, including
`single-fork-ab.Kt7mQw5F` and `single-mm-compact.8RKmenqp`. Functional suites:
`gflux-fork-rewrite.4yov4nxf`, `gflux-syscall-work.uv_s9zz_` on 5418Y.
