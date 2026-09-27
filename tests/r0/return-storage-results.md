# Fork runtime and return-storage checkpoint

2026-09-27. B/zpoline and MPK remain enabled. Ordinary ELF backing and the
sealed-only execution-image scope are unchanged. No R0 ABI or host module
change; all builds/tests run on ne5260m7-5418y, up to 16 build jobs.

## Retained changes

- Insert the already allocated private runtime-header page with Linux's
  `vm_insert_page()`, retaining normal page references, rmap and PTE admission.
  Avoid the remote-GUP/fault round trip used to map that same owned page.
  VM_DONTCOPY remains: every fork creates an independent child header.
- Use eight cacheline-separated operand slots in the header's unused tail.
  Each slot holds the 136-byte POP prefix; syscall/return-IP offsets and the
  4096-byte header size are unchanged and checked. The common first-task path
  avoids a separate operand page and three page-table pages (16 KiB).
- More than eight live slots use the original separate read-only aliases.
  Overflow retirement still clears PTEs and completes invalidation before
  freeing memory. Inline retirement clears/reuses only owned bytes in the
  existing header; it does not change a PTE or free/reassign that page.
- Retire inline storage synchronously only for the current task after it has
  dropped/switched mm, in non-atomic IRQ-enabled context. Exit already revoked
  its committed-return record; exec changed roots. Non-current, atomic,
  IRQ-off and overflow cases retain the workqueue path. mm_count protects the
  header through retirement; borrowed active_mm lifetime is unchanged.

The earlier VMA-descriptor inheritance experiment was rejected and is not
included. These changes do not defer child setup past the parent's fork return.

## Coarse attribution, explicitly diagnostic

An instrumented derivative of the AE source enables MM probes only around its
worker's 2000-fork loop. It is **not** the unchanged primary timing binary.
Three runs, no per-PTE clock probes; aggregate average intervals before changes:

| Interval | Average |
| --- | ---: |
| Fork mmap transaction | 32.805 us |
| Return preparation, including runtime | 7.112 us |
| Runtime preparation (nested) | 4.894 us |
| Root registration round trip | 1.477 us |
| Uaccess state initialization | 0.882 us |
| Rewrite record inheritance (nested in mmap) | 0.225 us |
| Rewrite mutex wait | 0.060 us |

Do not sum nested intervals or call root registration the total R0 cost.
Fence totals include parent, child and teardown work across the loop, not
only the parent-side timed window. The remaining generic fork/user-return
work has not been exclusively attributed. In particular post-fork user COW
faults inside libc can remain inside the AE interval after kernel fork phases.

## Uninstrumented AE result

Same unmodified AE source and freshly built ELF in every variant, original
host loader/libc, fixed 2 GHz, Turbo off, one Linux worker on CPU3, sidecar CPU2,
backend CPU0, 1 GiB. Compact code is enabled in all variants. No MM/PTE probes,
boot selftests or execution-image conversion. Builds finish before timing.
Six alternating blocks; each case runs `fork 1 2000`, 12000 forks per variant.
The table aggregates the AE **means**, not medians or total lifetime:

| Variant | Mean cycles/op | At 2 GHz |
| --- | ---: | ---: |
| Source-PTE checkpoint | 115674.64 | 57.837 us |
| Direct header insertion | 114187.17 | 57.094 us |
| Plus inline operands, deferred retirement | 110658.41 | 55.329 us |
| Plus synchronous eligible inline retirement | **108783.84** | **54.392 us** |
| Paired native Linux | 59677.36 | 29.839 us |

Combined improvement is about **6.0%**; gFlux is still about **1.82x Linux**.
This reduces fixed work, not the structural anonymous-code PTE-copy burden.

A separate complete-lifetime fixture uses one extra code page and no child
code-page calls; three alternating blocks, six runs of 64 forks per variant.
Medians of per-run medians (overlapping intervals must not be summed):

| Variant | Parent return | Child first return | Fork/exit/wait |
| --- | ---: | ---: | ---: |
| Source-PTE checkpoint | 56.348 us | 93.564 us | 161.743 us |
| Direct header insertion | 56.292 us | 93.166 us | 161.616 us |
| Plus inline operands | 55.154 us | 90.568 us | 154.879 us |
| Plus synchronous inline retirement | **53.104 us** | **88.937 us** | **149.658 us** |

Complete lifetime improves about **7.5%** in this fixture. It is not the AE
benchmark and is not a fork+exec result. Hardware/layout/cache effects are
included; these are not exclusive instruction-level causal measurements.

A three-pair PF/MM check during closeout records median ticks before/after:
anonymous write fault 4240/4308, warm write 78/78, 257-page RO mprotect
20544/20458, RW mprotect 30346/30088, 4-MiB munmap 77782/78208. The small PF
increase (~1.6%) is retained, not described as a general MM speedup. Evidence:
`return-final-mm.EGRtdp1c` under the same outer evidence directory.

## Validation and evidence

- Final version: all **17 fork** cases, including the new return-storage
  stress; all **17 syscall-work** cases; remote make check pass.
- New stress: 16 simultaneous threads over three rounds, per-thread signals,
  concurrent parent/child execution, recreation after retirement, and denied
  App writes to the header page. It crosses the eight-slot inline capacity.
- MPK-on SMP, MPK-off SMP and MPK-on UP smoke logs pass, including context,
  signals, COW and committed-return-window tests. No physical AMD claim.
- An NFS scratch-directory cleanup error interrupted one diagnostic build;
  the normal patch/build checks were rerun successfully, not bypassed.

Evidence under the outer `evidence/mm-20260925/ne5260/return-storage/`:
`ae-fork-1w1c.n875c9ei` preserves unchanged source, compiler flags, exact ELF,
all image/runtime hashes and raw primary results. Twelve `gflux-exec-image.*`
directories contain the complete-lifetime samples; their metadata identifies
each frozen image. Diagnostic baselines: `ae-fork-probe.gt_s5hwa` and
`ae-fork-probe.khbwsyoe`. Final regressions: `gflux-fork-rewrite.yse3frfp`,
`gflux-syscall-work.8uqeuced`; the standalone capacity stress is also recorded
in `gflux-fork-rewrite.5usavsj8`. Smoke logs are `smoke-inline-sync-control-*`.

Outer reproducible runners: `run-ae-fork.py` (accepts repeated --image and
--repetitions), and `run-ae-fork-probe.py` with the separately named diagnostic
derivative `ae-fork-probe.c`. AE reference files were not modified or executed
through the module-loading Flux scripts.

Final frozen timing ISO SHA256:
`22229c7198d2cdcf09323714bab2ccee07293fec6fbdccb869b4cf0a46a4d64a`.
Final validation ISO SHA256:
`276d706c7853b004edff16b6957e96495ec9eb1aad87221618f4d1691d620cee`.
