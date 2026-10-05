# Inotify06 kernel permission fault recovery

The original `inotify06` workload can fault in the shared syscall entry while
accessing a task field. Fault captures on the `ba9a79bd5` baseline show captured
kernel PKRU zero, the expected hardware root, and a writable key-zero direct-map
leaf. The gate and syscall entry bytes match the frozen ELF. A sparse host trace
covered all five vCPUs of a failing VM without a KVM page-fault injection or
exception-delivery event. This narrows the origin but does not establish a
processor erratum or a platform root cause.

In an isolated R0 control, reasserting the already captured value zero, without
flushing translations, allows one real failing instruction to complete and the
original workload to exit. The first fault remains classified as a failure in
that diagnostic control. Normal R0 exception entry already performs that same
write before delivering the captured context to R3.

R3 now permits one retry when all of the following hold:

- The captured domain is the kernel, with kernel PKRU zero and a data PKU fault.
- The instruction is in kernel text and its stack belongs to the current task.
- R0 validates the current active-mm handle and confirms the loaded root.
- Every walked table is inside the reserved table pool.
- The faulting address uses the permanent writable, NX, key-zero RAM direct map
  with the expected physical address.

The retry preserves the saved instruction, registers, PKRU and mappings. It
does not flush translations. A task-owned token rejects another fault until
the next application return, including across scheduling or migration. Fork
children start with a fresh token. Unmatched faults retain the ordinary fault
path. Recovery is reported in a rate-limited warning.

`tests/apps/native-kernel-pkey.c` checks 256 genuine application denials:
kernel reads, kernel writes, writes to a read-only user page, and accesses to an
unmapped page. It checks the signal address and saved hardware fault information,
then performs a normal syscall between attempts. It is a guest-only program.
The program requires an MPK-enabled guest image. The existing
`native-fault-state` program also exercises signal frames, SIMD
state, COW, nested signals and sleeping faults.

Validation records are kept separately from the historical full LTP results.
The first candidate incorrectly supplied zero to the handle-based `MM_ROOT`
operation, so its guard rejected the fault. Its panic is retained and that
candidate was rejected. The corrected candidate supplies `active_mm`'s handle.
No new full LTP batch is authorized by this change.

The corrected SMP/MPK image and nine matching guest modules build successfully.
The declared validation cohort completes all 45 launches: 32 candidate
`inotify06` runs, eight baseline `inotify06` controls, two startup checks, two
permission regressions and one fault-state regression. All complete without a
panic. Five candidate workload runs actually exercise recovery, with at least
29 logged recoveries, and then exit successfully. The warning is rate limited,
so the log count is a lower bound. This is direct recovery evidence; the eight
non-failing baseline controls do not estimate a failure-rate reduction.

The application-denial regression passes on both images, and the candidate
passes `native-fault-state` and `make check-r3-abi`. The original `inotify06`
executable, command, loops and timer are unchanged. Its executable hash matches
the frozen original corpus. The four maintained kernel source files are
byte-identical to the candidate's recorded build inputs.

Local evidence is in the sibling artifact repository under
`results/ltp/ar200ca-20261005/migration/recovery-candidate/`, including
`validation-summary.json`, all 45 ordered results, logs, commands, configuration,
source manifests, rejected first candidate and ABI output. Frozen images remain
in the isolated remote LTP workspace. Platform cause and long-duration recovery
frequency remain open; this change supplies a bounded, observable recovery.

The subsequent [SMP performance acceptance](inotify06-performance.md) completes
130 matched launches of eight Flux AE microbenchmarks and five stock LMbench
cases. The largest positive median change is 1.46%; thread yield adds 0.77%
and process yield is effectively unchanged. All runs pass without an observed
recovery warning. These timings cover the ordinary path on the reference Xeon
host, separately from actual recovery on the Core Ultra host.
