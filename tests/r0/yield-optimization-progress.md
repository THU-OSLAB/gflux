# Integrated yield optimizations and experiment record

2026-10-05. The validated changes are integrated at the user's request.
The original Flux performance target is **not yet achieved**. Further work
now focuses on explaining the UP/SMP difference. Original SMP measurements remain in
[flux-ae-yield-results.md](flux-ae-yield-results.md).
The matched current-source worker-count analysis is in
[up-smp-yield-analysis.md](up-smp-yield-analysis.md).
Its subsequent 40-run factorial comparison holds the production R3 ELF
and one Linux worker fixed while starting two or four R0 CPUs. The thread
gap follows R3's compiled UP/SMP configuration, not extra R0 startup alone:
UP remains about 859–867 cycles/op and SMP about 1230–1233 cycles/op.
The subsequent component study identifies PELT load statistics and
uncontended SMP synchronization as the dominant root cause. Fixed-image
ablations explain about 84% of the matched thread gap, with automatic rseq
enabled. Hardware counters distinguish the PELT instruction work from
roughly ten retired locked loads per benchmark op. These are diagnostic
contrasts; production functionality and runtime source are unchanged.
The subsequent [SMP optimization](smp-yield-optimization.md) separates
current-task rseq notifications from atomic remote resume work. Full SMP
three-worker medians improve from 1249.96 to 1191.80 thread cycles/op and
4511.32 to 4412.81 process cycles/op, with complete work retained. PELT/SRCU
substitution and an incomplete-notification prototype were withdrawn.

## Acceptance and measurement

Acceptance uses UP, `PREEMPT_NONE`, and `HZ=100`, with MPK, kernel rseq, and
glibc's automatic rseq registration retained. SIMD/FP state, signals, ptrace,
and SMP/TLB correctness remain requirements. The Flux paper reports 573
cycles/op for thread yield and 2872 for process yield; the historical AE
record reports 350.05 and 3081.67 respectively. These references have not
been rerun as a Flux-kmod comparison in this work.

All builds, experiments, and raw results run on `100.100.0.47`, under NFS
`/mnt/u/tiankaifu/flux-gr3-yield-fault-20261005/`. Benchmark acceptance reuses
the unchanged Flux AE ELFs pinned in the original report: `bench yield`
with one million worker yields, and `bench_multiproc yield 4 5000` with
20,000 child yields. Parent yields are included in elapsed time. Each sample
starts a fresh VM, with no concurrent benchmark VM or build. Host CPUs stay
at 2 GHz with turbo disabled.

The UP resource profile has two outer vCPUs and 8 GiB: one R0 sidecar and
one R3 worker, on physical CPUs 2 and 3. SMP uses four outer vCPUs and three
R3 workers, with benchmark descendants pinned to R3 CPU 0. Results from
these resource profiles must not be mixed into one comparison series.

UP runs labelled below use `noautogroup`; autogroup and cgroup support remain
compiled in. This is a runtime scheduling policy setting, not removal of
kernel features. MPK-off and glibc-rseq-off diagnostics are not acceptance.

## Current evidence

Each number below is a median of the original program's reported RDTSC
ticks/op, labelled cycles/op. Source is based on `0ede886ce` plus the
uncommitted yield changes unless stated otherwise; exact image, launcher,
configuration, and benchmark hashes are in each run's metadata.

| Run | Samples per case | Thread yield | Process yield | Evidence directory |
| --- | ---: | ---: | ---: | --- |
| Initial integrated fault implementation, SMP | 5 | 2659.75 | 5820.79 | `../flux-gr3-yield-20261005/` |
| Optimized SMP, before the same-mm early return and initial-exec rebase | 3 | 1370.12 | 4508.88 | `measurements/smp-final/` |
| UP, before the same-mm early return | 5 | 877.32 | 3975.06 | `measurements/up-rebased-final/` |
| UP, same-mm early return | 3 | 862.51 | 3958.79 | `measurements/up-same-mm/` |
| Same frozen UP image, fresh control repeat | 3 | 861.49 | 3976.36 | `measurements/up-notify-control-repeat/` |
| Control, five interleaved repetitions | 5 | 862.65 | 3942.03 | `measurements/up-switch-paired-5/` |
| Lean R0 switch experiment, reverted | 5 | 848.30 | 3884.28 | `measurements/up-switch-paired-5/` |
| FPU scheduling helper organization | 3 | 842.04 | 3812.98 | `measurements/up-fpu-helpers/` |

The five-sample UP fault run on `up-rebased-final` gives file fault latency
181.4 ns and protection fault latency 806.8 ns. Evidence is in
`fault-results/up-rebased-final/`. This is the two-vCPU UP profile, separate
from the four-vCPU LMBench chart.

## Candidate implementation and invariants

- Only an untraced SysV CALL with no raw-syscall tag, TF, or pending XOL may
  discard caller-clobbered vector data. Raw Linux syscalls and exact-state
  paths retain full FP/SIMD preservation.
- Task-owned XSAVEOPT is used only for initialized, canonical state images.
  Software-edited control-only images force a full XSAVE before an exact
  save, preventing XSAVEOPT from eliding stale payloads.
- A suspended C CALL saves its actual x87 control word and MXCSR. Two
  eligible calls in one mm may pool caller-clobbered vector data, restoring
  different controls and clearing pending x87 exceptions before an incoming
  unmasked control word. Different-mm returns restore a private initialized
  vector image; another process's vector contents never become its state.
- The inactive-rseq fast path admits the full registered extent under one
  SRCU reader epoch, performs exact faultable CS/CPU/node/cid accesses, and
  preserves flags and extensions. Active critical sections and any access
  failure fall back to Linux's original fixup/retry/signal path.
- Generic Linux exit work still runs. Returning through the CALL ABI after
  that work requires equality of all 18 register words, SP, relevant flags,
  TLS, exec identity, and tracing state.
- Only task-owned USER/FPU flag bits use unlocked byte operations. Remotely
  written flags in other bytes retain their ordinary synchronization.
- R0 address-space activation combines root/generation lookup and residency
  publication under one authorization transaction and a slot lifetime lock.
  Owner checks, stale-handle rejection, fencing, and hardware-root activation
  remain. Scheduler switches between the same mm avoid a redundant R3 call.
- Compact PIC supports UP, the OCI builder respects visible `GFLUX_SMP`, and
  the boot preemption-count assertion accounts for `PREEMPT_NONE`.

Following the x86 FPU scheduling structure, `asm/fpu/sched.h` owns
`switch_fpu_prepare()` and `switch_fpu_finish()`. `__switch_to()` calls those
helpers rather than expanding FP ownership, control-word, and restore logic.
Both helpers are always inline; the FPU save/restore conditions and private
state-image rules are retained. The task-owned byte flag operations are also
kept there: generic `set_ti_thread_flag()` is atomic and uses LOCK on SMP,
whereas the current generic non-atomic bit operation uses a word RMW. The
explicit byte operations avoid overwriting remotely modified flag bytes.

## Validation so far

`metadata/rebased-make-check-v3.log` passes the host suite, including 92 R0
unit tests and Linux patch transaction/restoration checks. It predates the
same-mm early-return change. Linux patches are applied persistently during
build experiments and must be reversed before rerunning transaction checks.
`metadata/rebased-make-check-v4.log` also passes, including the same-mm early
return and the subsequently rejected lean R0 candidate. Reverting that
candidate restores the earlier R0 switch implementation; no further source
change was introduced by the reversal.

The `selftest-final` SMP image includes the same-mm early return. Its boot
log confirms native PCID hits/tag reuse, private/kernel/lazy SMP TLB fences,
rewrite/GUP admission, copy retry, borrowed-root return, and direct fault
state preservation. Runtime regressions pass the fault-state fixture
(340,846 sleeping switches), 40,000 FP-control CALL yields including unmasked
exception isolation, 20,000 process CALL yields with vector isolation,
8192 raw AVX/opmask switches, and XOL state checks. Logs are in
`regressions/selftest-final-*/`. Final validation of any further changes is
still required.

The final FPU scheduling helper organization passes the full host suite in
`metadata/integration-make-check.log`, plus the `selftest-fpu-helpers` SMP
boot's PCID/TLB/rewrite/GUP/copy checks and all five runtime fixtures. The
fault-state fixture reports 325,060 sleeping switches; FP-control CALL,
process SIMD isolation, raw AVX/opmask, and XOL checks pass their existing
40,000/20,000/8192/8-round coverage. The initial launch before the new ISO
existed is retained as an infrastructure failure; the valid fault-state
evidence is `regressions/selftest-fpu-helpers-native-fault-state-v2/`.
The matching UP image's five-sample stock fault medians are file 181.1 ns
(179.7–181.4) and protection 754.2 ns (745.5–767.7), recorded in
`fault-results/up-fpu-helpers/`. No perf sampling is used for these timings.

The lean R0 switch additionally passes the `selftest-r0-lean` SMP boot's PCID,
private/kernel/lazy TLB, rewrite/GUP, copy retry, borrowed-root, and direct
fault checks. Its fault-state fixture reports 348,483 sleeping switches;
FP controls (40,000), process vector isolation (20,000), raw AVX/opmask
(8192), and XOL state checks also pass. The `trusted-checks` R0 build passes
the SMP fault-state fixture with 395,472 sleeping switches. Evidence is in
`regressions/selftest-r0-lean-*/` and
`regressions/selftest-r0-lean-trusted-native-fault-state/`.

The five-repetition interleaved comparison rotates three frozen images and
alternates case order, for 30 fresh VMs with unchanged AE ELFs and no perf
sampling. The lean R0 image's R3 `.text` and `.init.text` are byte-identical
to the control image's sections; non-code differences are the build banner
and two kallsyms offsets. Extracted ELF sections and comparisons are in
`diagnostics/r0-switch-image-diff/`. The small yield improvement did not meet
the original Flux performance target, and the fault comparison below rejects
the tradeoff. The lean R0 candidate is reverted in both source trees.

The same frozen UP lean image's five-sample fault run reports file 180.8 ns
(180.5–181.7) and protection 828.3 ns (807.2–844.7), in
`fault-results/up-r0-switch-lean/`. The contemporaneous interleaved protection
comparison gives control 796.0 ns (779.1–835.9) and lean R0 840.6 ns
(827.3–861.0), five samples each. Evidence is in
`fault-results/up-r0-protection-paired/`. The 5.6% protection-latency regression
outweighs the small yield gain for the requested combined goal. Correctness
tests passed, but this performance tradeoff is not retained. The exact cause
of the fault regression remains unproven; R0 code layout is a hypothesis.

## Rejected return-path experiments

These experiments preserve MPK and automatic rseq registration. Neither is
in the current source; source snapshots, images, and raw runs remain on NFS.

| Experiment | Thread median, n=3 | Process median, n=3 | Decision |
| --- | ---: | ---: | --- |
| Direct Linux notify-resume drain for yield, with full continuation checks | 893.00 | 3706.91 | Process gain, thread regression; reverted |
| Outline the unchanged generic slow CALL exit | 879.54 | 3901.93 | No thread gain; reverted |
| Inline the exact FP control-save body, on lean R0 base, n=5 interleaved | 866.40 | 3884.31 | No extra benefit over lean R0; reverted |
| Cold notify drain only with pending FP restore | 925.83 | 3777.32 | Thread regression; reverted |
| Compare actual FSBASE before TLS restoration | 875.98 | 3944.52 | No yield benefit; reverted |
| Cache task identity within syscall preparation and dispatch | 866.12 | 3924.33 | No stable yield benefit; reverted |

Evidence directories are `measurements/up-notify-drain-v2/` and
`measurements/up-outline-exit/`. A contemporaneous control repeat is shown
above. Earlier FP-control in-place saves and rseq register-copy assembly
also failed to produce a stable thread-yield gain and were reverted.

The pending-FP-restore-only drain runs Linux's rseq debug check, deferred
wakeup preparation, full notify-resume callbacks, all continuation checks,
and the existing FP/TLS exit preparation. It leaves pooled same-mm calls on
the generic path, but still regresses thread yield. Its source and evidence
are in `sources/up-restore-notify/` and `measurements/up-restore-notify/`.
`diagnostics/return-path-codegen/` extracts the frozen R3 ELFs and records
`syscall_entry_fast` disassembly: the candidate grows the stack reservation
from 184 to 216 bytes and the disassembled instruction count from 417 to
434. This establishes a code-generation change in the common entry even
when the helper is not used; it does not establish the exact cycle cost.

The FSBASE comparison experiment uses the actual hardware value after FP
preparation and restores every mismatch. Full generic exit work remains.
It gives thread samples 875.98, 875.49, 881.18 and process samples 4028.69,
3944.52, 3847.05, with no improvement over the control. Source and evidence
are in `sources/up-fsbase-if-changed/` and
`measurements/up-fsbase-if-changed/`. Neither experiment is in current code.

The task-identity experiment caches the task pointer for one resumed syscall
C invocation, retaining fresh reads of mutable state and all generic exit
callbacks. Its three thread samples are 864.55, 866.96, 866.12; process
samples are 3924.33, 3844.98, 3958.64. It does not improve the thread median
and the process change is within the observed spread. Source and raw runs
are in `sources/up-task-pointer-cache/` and
`measurements/up-task-pointer-cache/`; it is reverted.

## Process timing diagnostics

Separate diagnostic copies add per-child timestamps; they are not acceptance
benchmarks. The current frozen `up-same-mm` image gives 3958.95 cycles/op at
5000 iterations and 3978.98 at 100,000. Delaying child exit until after the
parent stops its timer gives 4085.90 at 5000, so exit cleanup is not the main
cause of the measured process-yield cost. In the ordinary runs, the last
child's end timestamp precedes the parent stop by only 72,496 and 59,234
cycles respectively. Evidence is in `diagnostics/process-tail/` and
`regressions/up-same-mm-diag-tail-*/`.

A further diagnostic records per-process `getrusage` switch counts. At 5000
iterations the four children switch 19,312 times in total and the parent
5139 times, giving 1.22255 actual switches per denominator operation. At
100,000 iterations the corresponding counts are 387,109 and 99,960, giving
1.2176725. Means remain 3958.55 and 3977.33 cycles/op. Thus increasing the
iteration count does not reproduce the earlier 2529.48-cycle profiling run.
That profiling run must not be used as current-image performance evidence.
Counts and timestamps are in `regressions/up-same-mm-diag-switch-count-*/`;
the diagnostic source is in `diagnostics/switch-count/`.

A matched profiling experiment uses the same frozen ISO and diagnostic ELF,
with `perf record -C 3 -e cycles:G -c 100000` and exception/NMI KVM exit
samples. Both R0 and R3 ELFs and symbols are extracted from that ISO, rather
than taken from a subsequently overwritten build output. Hashes, commands,
frequency settings, and raw samples are in `profiling/up-same-mm-count/`.

| Same-image diagnostic, 100,000 iterations | Child switches | Parent switches | Switches per denominator op | Reported cycles/op |
| --- | ---: | ---: | ---: | ---: |
| No perf sampling | 387,109 | 99,960 | 1.2176725 | 3977.33 |
| With perf sampling | 282,199 | 86,081 | 0.9207000 | 2387.92 |

Sampling measurably changes the scheduling outcome and the reported mean;
the faster sampled result is not a performance improvement. The exact
scheduler mechanism still needs investigation. Neither reported mean can
be interpreted as the isolated cost of one context switch.

The current gFlux and Flux AE `kernel/sched/fair.c` files are byte-identical
(SHA-256 `7d259d533ffb439992969e5d1d20b27dc64c9203f5c09e09f839047cbd4e40bb`).
This rules out a difference in those current source files, but does not pin
the scheduler configuration or the source used by the historical paper run.

An extended diagnostic counts parent yield calls as well as switches, while
keeping all child yields unchanged. It is not an acceptance benchmark.
`diagnostics/yield-call-count/summary.json` retains counts, derived ratios,
and raw-log hashes. The matched short/long sampling comparison gives:

| Child iterations each | Perf period, guest cycles | Parent calls | Total calls | Actual switches | Switches/call | Reported cycles/op |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 5000 | None | 5256 | 25,256 | 24,586 | 0.97347 | 3945.96 |
| 100,000 | None | 100,061 | 500,061 | 485,810 | 0.97150 | 3927.95 |
| 100,000 | 100,000 | 97,700 | 497,700 | 371,799 | 0.74703 | 2441.45 |
| 100,000 | 10,000,000 | 100,174 | 500,174 | 485,054 | 0.96977 | 3936.72 |
| 1,000,000 | 10,000,000 | 999,930 | 4,999,930 | 4,838,081 | 0.96763 | 3891.55 |

In the matched 100k comparison, high-rate sampling changes the total call
count by only about 0.5%, but changes actual switches by about 23.5%. The
10-million-cycle period brings timing and switch ratio close to the
uninstrumented diagnostic. This provides a more useful profiling setting;
formal acceptance remains uninstrumented and uses the unchanged AE ELFs.

`profiling/up-same-mm-call-count-lowrate-long/` contains the frozen-ISO R0/R3
ELFs, symbols, hashes, frequency settings, commands, samples, and mapped RIP
counts. Prominent non-idle symbols include R0 `tlb::activate_root` and
`mm::switch`, and R3 address-space activation, rseq/uaccess, exit preparation,
and scheduler functions. These are whole-run samples including boot and
startup, not percentages of an isolated timed region. Sparse-sampling
variance also limits conclusions about small differences.

## Archived source cleanup

The earlier `flux-gr3-fault-latency-20261004/src` archive had been used for
initial yield prototypes. Its 13 modified architecture/series files are now
restored byte-for-byte from commit
`78c041bbb9c2d2cc1967d127bac9065265dbd996`; the three added rseq prototype
files are removed, and the eight original Linux patches verify in base
state. This archive is separate from the current experiment source. A
reversible snapshot and before/after hashes are in `cleanup/old-fault-src/`.
Frozen images, launchers, logs, measurements, and figures remain intact.
