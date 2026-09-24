# Native entry / shared timer regression (2026-09-24)

All compilation and execution was on oslab-xeon-5418 through the configured
oslab-i9-9900 SSH jump. No local compilation, Flux kmod, 225H execution or kernel
switch was used. Standard KVM remains loaded.

## Final verification

- Native R3 ELF and embedded R0 builds: SMP MPK-on, SMP MPK-off, UP MPK-on.
- KVM production-path smoke: MPK-on 25 seconds; MPK-off and UP 12 seconds each.
  All passed. This includes application fault/signal/SIMD/JIT/fork tests,
  borrowed-mm/root regression, and the five committed-return windows where
  applicable. UP explicitly skips only SMP-dependent tests.
- make check: 21 gflux-env tests, 75 R0 library tests, notification/exception/
  UAPI/shared-timer C ABI checks passed.
- R0 all-feature clippy with warnings denied passed.
- Native make install and installed-header ABI test passed under
  /tmp/gflux-native-install.lzRjoIlb.
- Relocated OCI init compiled with -Wall -Wextra -Werror and explicit quoted
  UAPI include path. This is an object-build check, not a full OCI workload run.
- Build disassembly checks reject R3 IRET/UIRET, locked IRQ scratch BTS/BTR,
  hardware UINTR instructions and direct R0 gates in clockevent programming/
  cancellation/claim functions.
- FNET/SPDK source directories and their public headers are unchanged.

The first relocation compile exposed a relative MPK include pointing into the
old arch directory. It was fixed to use the shared quoted UAPI include directory
in build-libc-init.sh; the repeated compile passed.

## Cross-core production IPI

Same benchmark source and fixed direction for both images: Linux CPU0 sends to
Linux CPU1, physical cores 21 to 22 on the same socket, sidecar on CPU20, extra
worker on CPU23. MPK enabled. 64 warmups and 1024 one-outstanding samples per
boot. Three alternating baseline/new pairs, no concurrent build by this task.
Metadata records host load; this was not an exclusively isolated host.

The baseline is the previously committed 814536a52 checkpoint
(checkpoint-pinned.iso), not the earlier pre-local-return baseline.
The new image includes the shared timer, native entry organization and removal
of the two CPU-local scratch LOCK prefixes.

Units are TSC cycles. Columns show the median of three per-boot medians and the
median of three per-boot p95 values; these are not pooled-sample percentiles.

| Stage | Baseline median | New median | Baseline p95 | New p95 |
| --- | ---: | ---: | ---: | ---: |
| send-call | 1528 | 1514 | 1540 | 1524 |
| send-to-handler | 5596 | 5558 | 5646 | 5614 |
| handler-to-resume | 454 | 452 | 546 | 538 |
| send-to-resume | 6062 | 6006 | 6128 | 6106 |
| sender-observed | 6458 | 6338 | 6562 | 6490 |

The end-to-end median change is about 0.9%, within the scale of observed
between-boot variation. This does **not** establish a meaningful IPI speedup.
Both versions have approximately 2.27M-cycle outliers. No host scheduling /
VM-exit trace was collected for these samples, so their cause is unresolved.

This receiver is a real R3 kernel thread. The benchmark includes its production
interrupt return, but is not an application-domain PKRU return benchmark, a
pthread_kill/signal measurement, or a pure hardware IPI measurement.

Raw final evidence on 5418:
`/tmp/gflux-build.pJfdnPJQ/evidence-native-entry/final/`.

| Image | Evidence directory | End-to-end median | p95 | Maximum |
| --- | --- | ---: | ---: | ---: |
| baseline | `gflux-r3-ipi.2I1OBc1w` | 6062 | 6128 | 29476 |
| baseline | `gflux-r3-ipi.LJvkgj2h` | 5986 | 6076 | 22232 |
| new | `gflux-r3-ipi.gJOiy0sj` | 6096 | 6172 | 28694 |
| baseline | `gflux-r3-ipi.r0Hktcck` | 6068 | 6150 | 2277608 |
| new | `gflux-r3-ipi.tOckgWZe` | 6006 | 6106 | 2269982 |
| new | `gflux-r3-ipi.w5zYNhbr` | 5944 | 6044 | 23584 |

An earlier three-pair run before removing LOCK reported 6104 -> 6060 cycles;
it is retained under the parent evidence directory, but is not the final
result. Its new-image 2.3M-cycle outliers were also retained rather than filtered.

## Timer interpretation

Programming, cancellation and delivery claim operate on a shared, aligned
deadline in R3. Only registration enters R0. The native object disassembly
shows no privilege gate or integer division in gflux_clock_next_event.
Sidecar expiry still performs the existing cross-core notification.

The clockevent floor changed from 50 us to 1 us; sidecar sampling remains 2 us.
These are programming/polling parameters, **not measured end-to-end timer
latency**. A dedicated timer latency distribution remains to be measured.
See [the protocol](native-entry.md) for cancellation/rearm races and ownership.

The ordinary-PF RF full-context return cost is unchanged and remains a known
optimization limitation.

## Frozen image provenance

All paths below are under
`/tmp/gflux-build.pJfdnPJQ/evidence-native-entry/` on 5418.

| Image | SHA256 |
| --- | --- |
| mpk-verified.iso | `2e9a713e9010c4eeba7e54b9216f7070b4c0cb9afb0000893fdd808a03a29f1b` |
| off-verified.iso | `1213131a84306994c0b5ca2264fe6055d8cf4bdc1054c20f414706ffd6aabe10` |
| up-return-verified.iso | `084e1603c703bc76dddac6126dcdbc74cd81f67da312437630430eff22c067e6` |

Baseline checkpoint SHA256:
`507f8acffa0861cf87cabf7b73df23a1fe895d6c5ee76f42029652674ffcab1d`.

The final smoke logs are smoke-{mpk,off,up-return}-verified.log in the parent
evidence directory. Sources remain uncommitted after 814536a52. The unrelated
pre-existing whitespace change on syscall table row 32 was preserved.
