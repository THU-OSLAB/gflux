# SMP yield: preserve complete work while separating local rseq notifications

2026-10-05. This change retains SMP, full PELT accounting, SRCU ordering,
MPK, automatic glibc rseq, signals, task-work, FPU state and TLB protocols.
It reduces ordinary rseq notification overhead rather than disabling work.

## Implementation and ownership

Current-task rseq events use TIF_GFLUX_RSEQ (bit 14). A scheduled task owns
byte 1 of its thread flags; the flag uses byte-sized operations so remotely
written flags in other bytes are preserved. Notifications for a different
task, including fork/migration, retain the original atomic TIF_NOTIFY_RESUME.
Remote task-work writers are unchanged and never write the new private bit.

The return loop clears the private event **before** executing callbacks, so
a subsequent preemption can requeue work. Both paths execute the same full
resume-work body, including task-work, cached-key cleanup, memcg handling,
block-cgroup throttling and rseq. When a generic notification was observed,
its atomic clear and task-work publication barrier remain. Otherwise any
new generic flag is left set for the next return-loop iteration.

The CALL-ABI fast exit checks the complete EXIT_TO_USER_MODE_WORK mask,
including the new bit and generic notifications/rescheduling. Active rseq
sections, failed admission/copies, faults, tracing, signal/register changes
and exact-state returns retain their existing protocols. The existing
18-word register comparison and FPU scheduling helpers are unchanged.
Generic Linux changes are maintained in patch 0018; Linux bases are pinned
and patch transactions restore them. The preserved FPU ownership comment
now names the additional task-owned rseq flag.

## True SMP timing

Both images run four outer CPUs with three online Linux workers, 8-GiB outer
RAM and the common 2,013,130,752-byte Linux RAM lease. R0 is on host CPU2;
benchmark descendants inherit guest CPU0 on host CPU3; other workers use
host CPUs4/5 and the backend uses CPU0. PREEMPT_NONE/HZ100/noautogroup,
fixed 2-GHz host limits and disabled turbo match. MPK, rseq and cgroup support
remain enabled. No diagnostic feature-off controls or perf sampling are used.

Five rotating repetitions per variant/case use fresh VMs and unchanged Flux
AE ELFs: one million thread worker yields and four children with 5000 yields
each. Parent polling is included in elapsed cycles; these are whole-benchmark
cycles/op, not isolated context-switch costs. All 20 runs pass.

| Metric | Control median | Candidate median | Change |
| --- | ---: | ---: | ---: |
| Thread yield, cycles/op | 1249.96 | 1191.80 | -4.65% |
| Process yield, cycles/op | 4511.32 | 4412.81 | -2.18% |

Stock LMbench uses the same SMP resource profile, with five repetitions per
image/case. All 20 runs pass. These fault batches run control then candidate;
they are not an interleaved estimate of a small effect.

| Fault metric | Control median/range, ns | Candidate median/range, ns |
| --- | ---: | ---: |
| File page fault | 272.4 / 267.1–275.5 | 263.7 / 260.8–272.1 |
| Protection fault | 763.7 / 723.9–801.0 | 779.2 / 702.6–799.5 |

Protection-fault median is about 2% higher, with overlapping sample ranges;
no protection-fault improvement or statistically established regression is
claimed. File-fault median is lower, also with overlapping ranges. These
numbers must not be compared as identical configurations to earlier UP runs.

## Correctness evidence

The native-rseq-return fixture has two CPU0 actors acknowledge requests
after each actor poisons the kernel-published rseq fields. Acknowledgement
proves a preemption occurred after the canaries were written. The fields must
be republished before the CALL returns. All 20,000 observations pass on the
control and corrected candidate. The first prototype with an omitted CALL
pending-work mask fails this fixture, demonstrating that it detects missing
rseq work. The canary probe intentionally writes read-only ABI fields and
requires CONFIG_DEBUG_RSEQ disabled; it is a diagnostic correctness test.

The candidate passes the full SMP native-fault-state fixture, including
246,640 sleeping switches, demand/protection/COW/file accounting, siginfo,
altstack, nested signals, xstate, TF and rejected targets. Other passing
fixtures cover 40,000 mixed FP-control yields with unmasked-exception
isolation; 20,000 process-control/vector isolation yields; 8192 raw AVX/opmask
switches; and eight XOL roundtrips with seven rejection checks.

Upstream Linux rseq basic, per-CPU and MM-cid tests pass on CPUs0–2.
Six-thread increment/signal and buffer/yield stress cases each use 20,000
repetitions per thread and pass. The kernel selftest additionally checks
cross-CPU task-work publication after a stale private-only snapshot, retention
of the generic flag, and private-event requeue during a callback.

The required make check passes: patch transactions/restorations, architecture
layout/ABI checks, Rust checks and the application syntax checks. Evidence
uses the measured production image; separate GFLUX_SELFTEST images validate
kernel protocols without contributing acceptance timings.
The selftest boot passes the task-work publication/requeue test, three-CPU
callbacks, Linux/kernel/lazy SMP TLB fences, PCID, copy retry, direct-fault
state and local-return checks. The measured production image is restored
as the default ISO; kernel object caches need rebuilding after restoring
its non-selftest configuration.

## Rejected prototypes and provenance

- An inline PELT no-op guard plus atomic SRCU reader substitution gave thread
  1250.76 → 1246.66 and process 4512.87 → 4553.73. It was withdrawn entirely;
  snapshots and raw evidence remain in sources/smp-full-opt-v1/ and
  measurements/smp-full-opt-v1/.
- The first private-flag prototype omitted that flag in the CALL fast-exit
  check. Its 948.07/3852.75 timings skipped mandatory rseq work and are
  **invalid performance evidence**. All runs are retained with excluded.json
  in measurements/smp-rseq-owned-v1/; the new regression detects the omission.

All builds, experiments and raw evidence are on target 100.100.0.47 under
/mnt/u/tiankaifu/flux-gr3-yield-fault-20261005/. Final timing is in
measurements/smp-rseq-owned-v2/; the paired original ELF/config/image/launcher
hashes and all commands/boot logs are retained there. Fault evidence is in
fault-results/smp-opt-{smp-analysis,smp-rseq-owned-v2}/ and the linked launch
bundles. Regression output is in regressions/smp-rseq-owned-v2-*;
metadata/rseq-return-three-way.log records the positive/negative check.
metadata/smp-rseq-owned-v2-make-check-v2.log/.exit records the required check.
Linux-check NFS cleanup and harness-argument setup failures are retained;
they are not counted as passing runtime tests or performance samples.
