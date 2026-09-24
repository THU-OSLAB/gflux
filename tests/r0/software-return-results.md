# Software return: 5418 measurements, 2026-09-24

Baseline: `b129978a2`, with only the identical R3 IPI benchmark and its Kconfig/
Kbuild entries added. New implementation: the working-tree software-return
refactor. All builds ran on 5418 with 16 R3 build jobs, never locally.

## Headline: fixed sender and receiver direction

Implementation checkpoint: `297c770fb`. A benchmark-only follow-up explicitly
pins the sender to Linux CPU0 and restores its old affinity afterward; the
receiver is Linux CPU1. The runner rejects a boot with another direction.
Both baseline and checkpoint use the identical updated benchmark source.
This corrects the earlier test, which prevented migration during samples but
could start on another CPU after preceding initcalls.

All six fresh runs below used physical CPU21 to CPU22 on 5418 (CPU20 sidecar),
MPK-on, 64 warmups, and 1,024 samples per boot. The receiver is an interrupted
R3 kernel thread, not an App. Three alternating baseline/checkpoint pairs;
the table reports medians of the per-boot medians, in TSC cycles.

| Interval | b129978a2 + pinned benchmark | 297c770fb + pinned benchmark |
| --- | ---: | ---: |
| Send call | 1550 | 1514 |
| Send to handler callback | 5682 | 5566 |
| Handler callback to receiver resuming | 780 | 450 |
| Send to receiver resuming | 6460 | 6028 |
| Sender observes completion | 6874 | 6394 |

The receiver-resume endpoint improves about 6.7%; handler/return about 42.3%.
End-to-end per-boot p95 values are 6544/6526/6582 before and 6000/6240/6106
after. The new maximum across these runs is 29,922 cycles. This is still a
shared-host experiment, not a worst-case latency guarantee.

Evidence parent on 5418: `/tmp/gflux-build.pJfdnPJQ/evidence-return/`.

- Baseline directories: `gflux-r3-ipi.2TwEMscT`, `gflux-r3-ipi.lM0rPndn`,
  `gflux-r3-ipi.NAh93OBs`.
- Checkpoint directories: `gflux-r3-ipi.tolngJQV`, `gflux-r3-ipi.s2tT2U1k`,
  `gflux-r3-ipi.ipMyt8YO`.
- New ISO `checkpoint-pinned.iso` SHA256:
  `507f8acffa0861cf87cabf7b73df23a1fe895d6c5ee76f42029652674ffcab1d`.
- Baseline ISO `/tmp/gflux-return-baseline.EEeToB/build/gflux-with-r3.iso` SHA256:
  `ad8867968e88dba81be7973be0fa0d866a0387239553662ce6277f8ad0d284de`.
- Identical benchmark source SHA256:
  `2f0a588259ce8542b0357aa4e17fb20cac0e87bfadbfc769a261292aa6a8541c`.

## Earlier checkpoint run (direction not explicitly pinned)

One new run below, `Ge8H6hn3`, used Linux CPU1 to CPU0. These earlier results
are retained for provenance but superseded by the fixed-direction headline.

This is the version selected for the checkpoint commit. It uses
`DEFINE_PER_CPU_ALIGNED`, one GS-relative kernel return tail, and a per-CPU
mirror of the actual R0 root. A deterministic nofault test caught and verifies
the fix for lazy kernel threads whose borrowed `active_mm` differs from CR3.

Same 5418 setup, host CPUs 20/21/22/23, three alternating baseline/new boots,
64 warmups and 1,024 samples per boot. Values are medians of per-boot medians.
The receiver is a real **R3 kernel thread**, not an App-domain receiver.

| Interval (TSC cycles) | b129978a2 + same benchmark | Checkpoint |
| --- | ---: | ---: |
| Send call | 1528 | 1532 |
| Send to handler callback | 5636 | 5576 |
| Handler callback to interrupted thread resuming | 776 | 452 |
| Send to interrupted thread resuming | 6414 | 6020 |
| Sender observes receiver completion | 6836 | 6396 |

End-to-end receiver-resume improves about 6.1%, and the handler/return interval
about 41.8%. End-to-end per-boot p95 values are 6488/6496/6496 before and
6070/6148/6118 after. There are still large outliers (one new run reaches
2,242,336 cycles); this is not a worst-case latency guarantee.

Evidence under `/tmp/gflux-build.pJfdnPJQ/evidence-return/` on 5418:

- Baseline: `gflux-r3-ipi.BVnbOhoY`, `gflux-r3-ipi.q41Mr7jC`, `gflux-r3-ipi.aYppFsbc`.
- Checkpoint: `gflux-r3-ipi.XkIo04M8`, `gflux-r3-ipi.Ge8H6hn3`, `gflux-r3-ipi.qWxM1g6b`.
- `checkpoint-mpk-fixed.iso` SHA256:
  `0be81411862575c4ee4208186d75127ecbf5a0d147cbc2fd7c5d178524233d32`.
- `checkpoint-off-fixed.iso` SHA256:
  `bd004ceb552019b70b23c948591b3c0865cab5ea3b374d3224cd9a8269e1c414`.
- `checkpoint-up-return-fixed.iso` SHA256:
  `20d11a7f4e33b1cca39a258b04bc776474b032008a3eb521601822f9d6f274dd`.

SMP MPK-on/off and UP MPK-on application smokes pass, including the lazy-root
fixup, all five return-window probes and mm-private target isolation. MPK-on
was also held for 25 seconds, beyond the previously observed delayed failure.
UP explicitly skips the CONFIG_SMP-only notification test; it is not reported
as having passed that test. `make check` passes (21 environment / 75 R0 tests).
A final pointer-provenance cleanup in the GPR copy was rebuilt and checked;
the R0 .text section remains byte-identical to the measured artifact.

## Earlier iteration

The following timings precede the follow-up conversion of the protected return record
to Linux `DEFINE_PER_CPU_ALIGNED` and the single GS-relative kernel tail. The
frozen ISO hashes below identify the measured revision; they are not a fresh
performance measurement of that follow-up.

### Earlier paired R3 runs

Three alternating baseline/new boots, each with 64 warmups and 1,024 samples.
Host CPUs 20/21/22/23 are distinct physical cores on socket 0 / NUMA node 0;
CPU 20 is the sidecar. The benchmark uses real call-function IPIs and a pinned
R3 kernel-thread receiver, including its full handler and return. It does not
measure App-domain return or signal delivery. The shared host is not exclusive;
no compiler was observed at the start/end of this final batch. An earlier
CPU 2/3/4/5 batch is not the headline result because another user's compiler
was later observed on CPUs 2/3.

The table reports the median of the three per-boot medians, in TSC cycles.
Each phase is calculated from paired timestamps within each individual sample;
phase medians must not be subtracted to infer a pure hardware latency.

| Interval | Baseline | Local return |
| --- | ---: | ---: |
| Send call | 1604 | 1550 |
| Send to handler callback | 5776 | 5632 |
| Callback stamp to interrupted thread resuming | 780 | 466 |
| Send to interrupted thread resuming | 6552 | 6086 |
| Sender observes receiver completion | 6916 | 6486 |

The handler/return interval falls about 40%; the end-to-end interval falls
about 7%. This is not evidence that software send/receive overhead is minimal.
There are still long-tail samples; the raw logs retain min/p95/max.

Final artifacts on 5418, under `/tmp/gflux-build.pJfdnPJQ/evidence-return/`:

- New MPK-on ISO: `local-mpk-final.iso`, SHA256
  `769a577aa1b00ffe86d862e4a613ef868547d1e5157c4cef5c9462b706dd32b3`.
- New MPK-off ISO: `local-off-final.iso`, SHA256
  `f953be01b46811f2738638c3b93044e74180cbc256ac2c5af0f110c4affa272f`.
- Baseline summaries: `gflux-r3-ipi.WeYn4u6a`, `gflux-r3-ipi.8BzABZiB`,
  `gflux-r3-ipi.S2imLWjE`.
- New summaries: `gflux-r3-ipi.2GSKtKQ9`, `gflux-r3-ipi.sQo9UbUt`,
  `gflux-r3-ipi.JGih62WS`.

Each directory contains `metadata.txt`, `run-1.log`, and `summary.txt`.
Baseline sources/build are in `/tmp/gflux-return-baseline.EEeToB`.
The benchmark source SHA256 is identical for both builds:
`d73427929d3260c1d559ae43dd2e76da66462e9ae944aa9b1329e3e8b8f4c8c8`.

## R0-only diagnostic, not the production R3 return

One additional boot per version on the same physical cores, 1,024 samples:

| Interval | Baseline median | New median |
| --- | ---: | ---: |
| Empty notification syscall | 362 | 368 |
| Sender gate returns | 1296 | 1294 |
| Send to receiver R0 C-handler entry | 3314 | 3312 |
| Sender gate return to R0 entry, paired | 2018 | 2018 |
| R0 entry to C-handler end | 918 | 928 |
| C-handler end to minimal CPL3 dispatch | 334 | 334 |

This shows that removing the KICK handshake did not materially reduce the
sender gate in this test. The 2,018-cycle paired interval still includes the
receiver's low-level entry before its timestamp; it is not pure APIC latency.
These probes have their own return gate and cannot substitute for the R3 table.
Raw directories: `gflux-direct-ipi.iUA3tGW7`, `gflux-direct-ipi.7TzCwDYe`.

## Correctness and exit checks

- `make check`: 21 environment tests, 75 R0 library tests, and C ABI tests pass.
- All-feature R0 Clippy/linking and guard compile-fail doctest pass.
- Exported UAPI compilation passes with the new return contract.
- Final MPK-on/off four-vCPU application smokes pass, including fork, signals,
  red-zone/SIMD preservation, bad targets and single-step after a cold PF.
- All five return-window injection phases execute; the normal production
  recovery path handles them. The mm-private header check passes after fork.
- Separate trace (not a timing run): x2APIC selected, APICv/IPIv enabled,
  no intercepted ICR MSR `0x830`; APIC_WRITE events are confined to startup.
  This is **not** zero exits for the VM: other host interrupts, I/O and EPT
  exits are present. Evidence: `kvm-return.data`, `kvm-return.txt` in the same
  evidence parent, from the earlier software-return build before header isolation.

KVM was repeatedly removed by an external activity between QEMU runs. The
final paired batch retained one empty KVM VM handle (no vCPUs/RAM execution)
to keep the module loaded, then closed it; this task never unloaded KVM.

## Known cost, not hidden by the IPI result

Ordinary hardware PF frames carry RF. Preserving it without R3 IRET uses the
explicit R0 context-resume path. The 64-page PF test now reports 64 resume
gates, zero gate-free samples and zero MM fences. This is a real regression
relative to the old local-IRET PF path, not a completed exception optimization.
See `software-return.md` for the protocol argument and its assumptions.
