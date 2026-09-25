# MM / rewrite / ptrace validation — 2026-09-25

Implementation recorded through `b65f13f9d`, in a series based on `e52e26094`.
Tests ran on matching file contents before the commits; intermediate commits
were not each rebuilt. All C/Rust compilation and VM execution took place on
Xeon 5418Y hosts, with 16 build jobs. No local compilation, Flux kmod, reboot,
or change to the user's playground/rootfs.

## Latest: PCID-aware shootdown and overlapped delivery

This round changes R0, not the R0 ABI or the lock algorithm:

- Publish all exact-target requests before sending IPIs; use one x2APIC
  publication barrier for the batch. Every ICR remains physical, fixed/edge,
  no-shorthand. No APIC broadcast or new vendor-specific instruction.
- Resolve the PCID on the receiving CPU using owner, capability handle and
  root, never the sender's numeric tag. Private mappings invalidate that
  context; shared-kernel mappings retain the conservative all-context flush.
- With adjacent observed generations and an aligned range of at most 16
  pages, use INVLPG when the root/tag is currently loaded, otherwise INVPCID
  type 0. Larger ranges or missed generations use type 1. Missing identity,
  PCID or INVPCID falls back to the existing full flush. The 16-page ceiling
  is a conservative policy, not a measured universal optimum.
- Send remote IPIs before performing the sender's local invalidation, so
  delivery and local work overlap. Return still waits for both local work and
  every remote ACK; IRQ-off waiters still assist incoming requests.

The immutable descriptor lives on the sender's R0 stack until every ACK is
acquired. The coordinator serializes publishers; receivers mask interrupts,
copy before invalidating, and ACK only afterward. Late IPIs check generation
versus ACK before touching the pointer. Request and ACK retain separate cache
lines. Full flush preserves tag identities but clears validity generations:
current CR3 may refill without another activation, so forgetting its identity
would be unsafe for a subsequent targeted fence.

### Controlled throughput: eight runs per case

ne5260m7-5418y, all CPU policies fixed at 2 GHz, Turbo disabled; MPK-on,
four vCPUs (one sidecar, three Linux CPUs), same pinning/runtime as below.
Baseline and final ISO contain the **same R3 ELF**; only R0 differs. MM phase
probe and path counters are off. Four alternating blocks, two runs per block,
8192 RO/RW pairs per worker, independent-mm fillers on unused worker cores.
Values are median mprotect operations/s, not IPI latency or schbench RPS.

| Workload | Workers | Before | After | Gain | Paired Linux, after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Independent mms | 1 | 399012 | 427693 | 7.2% | 1190375 |
| Independent mms | 2 | 780297 | 847605 | 8.6% | 2375067 |
| Independent mms | 3 | 1175499 | 1265893 | 7.7% | 3589413 |
| Shared mm | 1 | 400748 | 429017 | 7.1% | 1196118 |
| Shared mm | 2 | 174636 | 185719 | 6.3% | 311704 |
| Shared mm | 3 | 157912 | 170594 | 8.0% | 270682 |

All eight final guest results exceed all eight baseline results in each case.
Three-thread shared-mm ranges are 156169–160404 before and 169083–172548
after. Linux's three-process median varied from 3425750 in baseline blocks
to 3589413 in final blocks; retain this control drift, rather than claiming
precise cross-system ratios from a single run.

Staged trials found little shared-mm benefit from batching or INVPCID type 0
alone. The combination of current-tag INVLPG and local/remote overlap gave
the clearest improvement. Separate 256-page working-set trials also ran;
they are exploratory, not part of the eight-run table. This is a modest
6–9% gain, not a resolution of the remaining R3 serialization or Linux gap.
The earlier phase breakdown below remains a **pre-shootdown-optimization**
measurement. A separate follow-up repacked the frozen before/after R0 binaries
with one identical probe-enabled R3 ELF, using three alternating runs per
variant, 4096 pairs per worker and residency fillers:

| Workload | R0 | Body | Rewrite wait | Rewrite held | R0 fence roundtrip |
| --- | --- | ---: | ---: | ---: | ---: |
| One thread | Before | 4288 | 206 | 3917 | 1654 |
| One thread | After | 4057 | 204 | 3689 | 1417 |
| Three independent mms | Before | 4467 | 206 | 4092 | 1803 |
| Three independent mms | After | 4114 | 206 | 3750 | 1456 |
| Three shared-mm threads | Before | 39168 | 26039 | 12778 | 7432 |
| Three shared-mm threads | After | 36241 | 24154 | 11739 | 6432 |

These are medians of per-run means in TSC ticks, including probe overhead;
nested wall intervals are not additive CPU profiles. In the shared case,
R0 roundtrip falls 13.5%, held time 8.1%, and body time 7.5%. The approximate
held-minus-fence remainder stays near 5300 ticks, and waiting still occupies
66.6% of the body. This explains why the whole-operation improvement is much
smaller than the R0 interval improvement, without establishing a hardware floor.

Source review also found ordinary data mprotect still takes the whole-mm
rewrite mutex, scans VMAs under mmap read lock, then enters Linux's mmap
write transaction. R0's outer mm lock encloses repeated internally locked
slot queries. Their individual costs remain unmeasured; changing lock
algorithms or removing executable-mapping synchronization is not justified.
Raw follow-up evidence and the analysis are alongside the earlier evidence
under `ne5260/tlb-ceiling/`; all 72 guest/host case results passed. A separate
host PMU trial lacked reliable guest-IP attribution and inflated latency;
its samples are excluded from these results.

### PF/MM/fork regression timing

Six runs per variant, alternating blocks, same uninstrumented R3 ELF.
Median of per-run medians, TSC ticks; Linux column combines twelve controls.

| Operation | Before | After | Paired Linux |
| --- | ---: | ---: | ---: |
| PF | 4501 | 4466 | 2606 |
| mprotect RO, 257 pages | 30552 | 30069 | 15083 |
| mprotect RW, 257 pages | 37683 | 37334 | 23803 |
| munmap, 4 MiB | 98029 | 95147 | 84664 |
| fork, parent return | 195915 | 197064 | 54297 |

No large regression is evident. Fork is 0.6% slower in this sample; do not
claim a fork/PF improvement from these small differences. These larger MM
operations do not receive the same gain as the one-page lock benchmark.

### Correctness, fallback and exits

Remote make check passes: 82 R0 and 22 env unit tests, all five diagnostic
link configurations and the existing ABI/PTE/build tests. Hardware selftests
cover private PFN replacement, unrelated tag retention, post-global-flush
refill followed by a private fence, shared-kernel mappings, inactive epochs,
tag reuse and IRQ-off/lazy cross-core progress. All 15 fork/permission/UFFD
cases and 17 syscall-work cases pass on the final validation image.

MPK-on/off SMP and MPK-on UP smoke pass, as do separate guest CPUID controls
masking INVPCID, PCID, or x2APIC. Optional targeted-PCID assertions explicitly
report `targeted=0` when the instructions are unavailable; ordinary mapping
and SMP tests still run. These are functional fallbacks, not claims of
zero-exit performance on old hardware or physical AMD validation.

A separate final-image perf trace covers boot and 49152 shared-mm mprotect
calls. It reports **zero INVLPG exits, zero INVPCID exits, and zero emulated
x2APIC ICR writes**. This is not a zero-exit VM: EPT, I/O, external-interrupt,
CR-access and other exits remain. Tracing was not enabled in timing runs.

The combined diagnostic-feature link exceeded the existing 2-MiB R0 image
window during development. Exception-probe totals now sum the five intervals
of each original sample at report time, eliminating a redundant per-CPU array;
all 64 samples and timestamp-order assertions remain. The reserved memory
window was not enlarged and no diagnostic feature was disabled.

Evidence under `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/tlb/`:

- Eight lock-result directories, in execution order:
  `gflux-mm-locks.i9x0t60t`, `65g9t0xk`, `fpzprb8u`, `i8fvl3lk`,
  `dgjmda3h`, `czoeabok`, `fhsmkbl2`, `lmiluy1l` (same prefix throughout).
  Each includes image/runtime hashes, per-run raw output and result status.
- `tlb-path-ab-2ghz.9uTdsQsF`, `gflux-fork-rewrite.8xmdfxh1`,
  `gflux-syscall-work.q3aevdlm`, `make-check-tlb-final.log`,
  `smoke-tlb-final-*.log`, fallback smoke logs, and `tlb-final-exits*`.
- Baseline ISO SHA256:
  `7928c71714e3912b474ef7c4852752b59e910c7094cc663fb3d6ce679a295bd0`;
  final timing ISO:
  `3a89f6b275567ab90faeb468edf3c152c95477dc16ff684a1ffd033b2a624755`;
  final validation ISO:
  `649c977affeee1aa59d168c36a1f372ec7c5e16e579f4048146532ca45070801`.

Next investigate the remaining per-mm rewrite/mmap critical-section overlap,
with new phase measurements before changing lock granularity. The existing
three-worker scaling does not establish a global R0-lock bottleneck at larger
CPU counts; no 16-core result is claimed by this round.

## Previous round: protection fast path and R0/R3 attribution

The previous round added a same-PFN data-protection fast path. It retains
Linux's get-and-clear transaction and reuses old admission only for ordinary
App-key NX mappings whose attributes change only in RW/A/D. EXEC, XOL, special
keys, UFFD-WP, PROT_NONE, new PFNs and rewrite quarantine use full admission.
PT-slot ownership is still checked. Under PTL, start made the PTE non-present,
so commit uses one aligned WRITE_ONCE; ordinary publication still merges A/D.
That round changed no R0 implementation, lock algorithm, shootdown protocol
or R0 ABI; the later R0 changes are reported separately above.

The 576-case bit matrix and special-state fallback tests pass, as do all
**15** fork/permission cases (including new RO/PROT_NONE/COW and UFFD-WP tests),
17 syscall cases, make check, MPK-on/off SMP and MPK-on UP smoke. Cross-core
tests observe 64 RO and 64 RW remote TLB events and verify mapping contents.
Expected-fault children disable core dumps to avoid host crash-reporting work.
The SMP benchmark's removed v1 stats reference and stale no-resume assertion
were repaired; the latter failure was reproduced on the baseline too. It
still checks that the retired notification-return gate is unused. Benchmark
source compilation is now included in make check.

### Three-way fixed-2-GHz A/B

Same platform, CPU placement and ELF/runtime control as the first round below;
six runs per variant, rotating order, 36 guest/host pairs. Values are medians
of per-run medians in **TSC ticks**. Phase instrumentation is disabled.

| Operation | PTE-once baseline | Admission reuse, CAS | Admission reuse, one store | Paired Linux |
| --- | ---: | ---: | ---: | ---: |
| PF | 4536 | 4489 | 4512 | 2608 |
| mprotect RO, 257 pages | 46856 | 36621 | 30677 | 15093 |
| mprotect RW, 257 pages | 51770 | 43911 | 38419 | 24562 |
| munmap, 4 MiB | 100608 | 98311 | 100192 | 84437 |
| fork, parent return | 195605 | 195865 | 201592 | 55041 |

Final RO/RW medians: **15.339/19.210 us**, down **34.5%/25.8%** from the
contemporaneous PTE-once baseline, and **2.03x/1.56x** paired Linux. PF/unmap
have no clear improvement. Fork is ~3.1% slower in this run: this is not a fork
optimization. Kernel layout shifts and run variation were not independently
isolated. Do not claim a universal speedup.

### MM lock scaling and phase attribution

`native-mm-lock-bench.c` alternates RO/RW on one private page per pinned worker,
using shared-mm threads or independent-mm processes. Allocation, population,
sorting and teardown are outside timing; result cells are cacheline aligned.
`--fillers` runs independent-mm spin helpers on unused worker CPUs, on both
host and guest. This prevents idle borrowed-mm residency from silently adding
shootdown targets. Helpers consume real cores and are explicitly reported.
Earlier no-filler results varied substantially and are not the controlled baseline.

Uninstrumented throughput: three-run medians, mprotect operations/s, 8192
RO/RW pairs per worker, same 2-GHz configuration:

| Mode | gFlux 1 worker | gFlux 2 | gFlux 3 | Linux 1 | Linux 2 | Linux 3 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Independent mms | 400536 | 780244 | 1174921 | 1197972 | 2390981 | 3591312 |
| Shared mm | 399853 | 175784 | 157668 | 1147609 | 313225 | 268798 |

Independent mms scale 2.93x at three workers: this workload does not establish
a dominant R0 global-lock bottleneck. Shared-mm operations serialize heavily,
including on Linux. Lock replacement alone cannot remove MM serialization.

The separate, default-off `CONFIG_GFLUX_MM_PROBE` times R3 mprotect, rewrite
lock waiting/holding and complete R0 MM_INVALIDATE round trips. Enable through
`/proc/gflux_mm_probe` only after workers are ready, disable after completion,
then read cumulative per-CPU counters. No live reset or in-loop printing.
Probe fields are plain data under per-CPU locks; normal-build symbol checks
confirm no probe implementation is linked. This does not change R0's ABI.

Instrumented **means per call**, median across three runs, TSC ticks, 4096
pairs per worker; nested spans must not be added as independent categories:

| Workload | R3 body | Rewrite wait | Rewrite held | R0 fence roundtrip (inside held) |
| --- | ---: | ---: | ---: | ---: |
| One thread | 4326 | 205 | 3959 | 1642 |
| Three independent mms | 4415 | 203 | 4053 | 1752 |
| Three threads, same mm | 38622 | 25701 | 12600 | 7417 |

For three shared-mm threads, waiting is ~66.5% of response time; R0 fence
round trips occupy ~58.9% of the observed held span. Probe overhead is included.
These are wall intervals, not exclusive CPU profiles: R0 roundtrip includes
the gate and possible return-boundary interruption; the residual can include
other R0 calls such as wakeups. One run had one background fence beyond the
16384 measured mprotect calls. R0 lock-wait time itself is not measured.

The evidence points to R3 serialization amplified by R0 remote invalidation,
not a universal R0-versus-R3 answer. Next measure PCID/range-aware invalidation
and batched exact-target IPI publication, then review rewrite/mmap lock overlap.
Never simply exclude borrowed-mm CPUs or acknowledge before actual invalidation.

Hardware constraint: Intel's x2APIC IPI-virtualization fast path requires
physical, fixed/edge, no-shorthand sends; broadcast is not a no-exit replacement.
See [Intel SDM Vol. 3C, sections 30.1.6.2 and 30.5](https://cdrdv2-public.intel.com/825750/326019-sdm-vol-3c.pdf).
No APIC broadcast, new ISA or TLB-policy change was implemented in this round.

Raw evidence in `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/`:
`prot-final-ab-2ghz.hdW2VaKd`, `gflux-fork-rewrite.4u904j_7`,
`gflux-syscall-work.3g2897yu`, `gflux-native-path.OcLHoU`,
`gflux-mm-locks.bfsye2k6` (uninstrumented with fillers),
`gflux-mm-locks.08pcjtt1` (four phases with fillers), and
`smoke-prot-control-{mpk,off,up}.log`. Earlier exploratory results are retained.
Timing ISO SHA256: `abf25dbf177a911dee7b7fc6a4cd6b7279fb02b96c2ed47270cff2429fce3dec`;
validation ISO: `64abac7948e92e8118fb4e671b54fb782c03debc1b9250e263a2a9d87dd655ee`.

## First round: implemented and checked

- The patch tool accepts Git and ordinary unified diffs, cross-checks targets
  with git's parser, and preserves path/transaction safeguards. All 13 tests
  pass, including reverse/apply of the real **three-patch series** in disposable
  files. The build entry uses this check.
- Fork uses generic begin/end hooks in `0003-mm-fork-snapshot-hooks.patch`.
  Begin precedes both mmap locks; one end label covers success, allocation/copy
  failures, and interrupted acquisition of the first mmap lock. End releases
  the rewrite transaction before userfaultfd event completion. Other
  architectures default to no-op; no R0 ABI change.
- Ptrace supplies GET_SYSCALL_INFO and the x86-64 NT_PRSTATUS general-register
  view, GET/SETREGS and GET/SETREGSET. The accidentally commented SYSEMU work
  logic is restored directly, **not** maintained as another patch.
- All **17 syscall-work cases pass**, including six 64-bit arguments, register
  view equivalence, partial writes, write/readback, SYSEMU side-effect
  suppression, seccomp, event notifications and restart semantics.
- All **13 fork-rewrite cases pass**, including clone/clone3/vfork, concurrent
  rewrite, RWX/COW/GUP and UFFD. The UFFD reader republishes executable memory
  before acknowledging the fork event. The injected run covers 192 allocation
  positions: 158 failures, 34 successes, 173 events, including **139 failed
  forks with completed events**. Recovery succeeds after each iteration.
- Decoder selftests pass for 64 FMA4 forms and nine added CET/SIMD/crypto/BMI/
  addressing forms, truncation and trailing-syscall boundaries. They decode,
  not execute, optional ISA.
- `make check` passes on ne5260m7: Python patch/layout/compdb tests, Rust fmt/
  clippy, 22 env and 79 R0 unit tests, five diagnostic link configurations,
  ABI/ELF tests, wake-policy matrix, and the new PTE-publication test.
- The PTE change below passes the complete 13-case fork and 17-case syscall
  suites again, including in-kernel PTE/PCID/shared-kernel/SMP-TLB tests.
  Separate ordinary application-smoke controls also pass: MPK-on SMP,
  MPK-off SMP, and MPK-on UP (one Linux CPU plus sidecar), including fault,
  signal, JIT, fork/COW and return-window checks applicable to each mode.

No failing test was removed or converted to SKIP. The first ptrace setter
mistakenly assumed private pt_regs order matched NT_PRSTATUS; tests caught it.
It now maps fields explicitly, and a write/readback assertion guards it.
The old fork-lock image has not been run as a negative control; interrupted
mmap-lock acquisition is source-audited, not deterministically injected.

## Real-library coverage: six pass, one real limitation

`test-oci-rewrite-libraries.py` reports each library independently and returns
failure if any member fails. The corpus's original bytes/hashes are retained.

| Executable PT_LOAD admission, withdrawal and republication | Result |
| --- | --- |
| libc, libm, loader, zlib, libstdc++, libgcc_s | PASS |
| libcrypto.so.3 | FAIL: mixed code/data |

The OpenSSL failure is at file offset `0xb672f` (segment offset 14127):
`62 4d ab ab e6 ...` belongs to an AES constant table embedded in executable
text, not a missing legal instruction encoding. Linear decode encounters
invalid EVEX-like bytes. This is a remaining compatibility limitation, not
a reason to silently skip arbitrary decode failures. The corpus is admission
testing, not a claim that every library API or optional ISA executes correctly.
Physical AMD execution remains untested.

Ptrace support is likewise not complete: debug registers, single-step,
FP/XSTATE regsets and application GS ownership remain unsupported. CALL-gate
registers retain their C ABI; syscall-info separately decodes Linux arguments.

## Fixed-2-GHz A/B: retain checks, remove duplicate PTE admission

`__set_ptes` previously called `gflux_prepare_pte` twice even for a single
entry. It now retains the first prepared PTE. The full batch is still checked
before any store; multi-entry batches still preflight every other entry.
The existing hardware A/D-preserving publication helper is unchanged.
The extracted production helper test checks 1–4 entry batches, each possible
failed admission, invalid counts and zero stores before successful preflight.

Final timing platform: **ne5260m7-5418y**, 24 physical cores, no SMT; Ubuntu
kernel 6.8.0-142, QEMU 8.2.2, GCC 13.3.0. At the user's explicit request all
24 CPU policies were set and verified to **min=max=2,000,000 kHz**; Turbo stays
disabled. The runner rechecks bounds before every guest/host run and records
them. Earlier 800–2000-MHz-policy samples are diagnostic only, not the final
performance table. APICv and IPI virtualization are enabled; no KVM parameter
or mitigation setting was changed.

Four vCPUs: sidecar on host CPU2, Linux workers on CPU3/4/5; backend CPU0.
The application pins itself to Linux CPU0/host CPU3. RAM 1 GiB, MPK-on,
SMP NR_CPUS=4, PREEMPT, HZ=1000. This is a single-worker PF/MM/fork measurement,
not cross-core IPI latency or the old UP Table 5 configuration.

Host and guest execute the **same benchmark ELF and original host loader/
libc bytes**. The guest explicitly invokes `/native-runtime/ld-linux-x86-64.so.2`
with that library path, outside OCI's Flux-runtime bind mounts. Both sides use
LD_BIND_NOW=1. Runtime hashes are recorded. gFlux still has additional runtime
mappings and rewrite-induced residency; identical ELFs do not make mm
footprints identical.

R3 SELFTEST, PATH_STATS and failslab are disabled in both timing images.
There are no snapshot ioctls in the timing runs. R0's existing always-on
per-CPU counters remain compiled; this is **observer-free timing**, not a claim
that all instrumentation has disappeared.

Three A/B blocks alternate variant order; each block runs two serial
guest/host pairs with reversed pair order. Six runs per variant and operation.
Each PF run has 4096 cold 4-KiB writes with a warmed leaf table; each MM run
has 16 operations; each fork run has 128 parent-return samples. Full samples,
tails and maxima are retained. Fork child-before-snapshot counts are zero.
Values below are medians of per-run medians, in **TSC ticks**, not pooled
percentiles or an isolated hardware instruction cost.

| Operation | gFlux before | gFlux PTE-once | Change | Paired host Linux with PTE-once |
| --- | ---: | ---: | ---: | ---: |
| Anonymous write PF | 4576 | 4518 | -1.3% | 2605 |
| mprotect RO, 257 pages | 61764 | 46968 | -24.0% | 15204 |
| mprotect RW, 257 pages | 64122 | 51968 | -19.0% | 23475 |
| munmap, 4 MiB | 100559 | 99633 | -0.9%, no clear win | 84344 |
| fork, parent return | 229754 | 198265 | -13.7% | 53460 |
| Warm store + timestamp fences | 78 | 78 | unchanged | 52 |

TSC is 2 GHz: final gFlux medians are respectively **2.259, 23.484, 25.984,
49.817 and 99.133 microseconds**. Medians of run p95s before/after are PF
6837/6761, RO 64780/52117, RW 67502/54679, unmap 109345/112225 and fork
281567/246174 ticks. The unmap tail did not improve; do not claim a universal
speedup. Host baselines remain separate from historical Flux: no Flux module
was loaded and no fresh Flux comparison is claimed.

## What this says about the next optimization

Counter-enabled diagnostics establish:
- Quiet ordinary PF: one exception/PF and one R0 context-resume, no fence,
  mm switch or TLB IPI. RF is deliberately preserved. The old benchmark's
  assertion that PF must never resume through R0 was wrong; it now records
  this path instead of rejecting the measurement.
- A 257-page mprotect has one fence/full flush, not one gate per page.
- A 4-MiB unmap has two fences/full flushes. No remote TLB IPI occurs in
  these single-worker windows.

Thus neither IPI delivery nor repeated per-page R0 entry explains the measured
mprotect gap. The observed A/B supports removing redundant PTE admission.
Further MM work should distinguish PTE admission/copy and return costs before
attributing the residual to TLB. A private-context TLB invalidation experiment
could preserve unrelated PCIDs, but needs shared-kernel/inactive-tag/reuse/
reclamation tests and independent A/B. No such change is claimed here.
Likewise, no kernel-base/layout, IPI or timer optimization was folded into
this experiment, and RF was not cleared to manufacture a faster PF result.

## BUG_ON code-size audit

Using the same actual Kbuild flags/config, compile two scratch mmu.c variants,
with BUG_ON disabled only inside `gflux_prepare_pte` in the second. No
assertion-free variant was booted or installed into the production source.

| Variant | Main text | Cold text | Total | Main static instructions | Main call sites |
| --- | ---: | ---: | ---: | ---: | ---: |
| Current, 11 BUG_ON checks | 1341 B | 960 B | 2301 B | 302 | 10 |
| Only this function's BUG_ON disabled | 655 B | 0 B | 655 B | 154 | 5 |

The source function spans 59 lines. Remaining work includes executable
admission, shared-page classification, rewrite quarantine, and PKRU/NX/user
bits. Static size is not dynamic instruction count; cold failure paths are
not executed in a successful operation. Security-boundary checks are not
automatically disposable debug assertions.

## Evidence and reproduction

Remote: `/home/tiankaifu/gflux-validation-20260925/` (`repo`, `rootfs`, `run`).
Use README's OCI harnesses with `repo/target/release/gflux-env`,
`validation-pte-once-ne5260.iso`, `rootfs`, and
`/home/tiankaifu/gflux-playground/state/virtiofsd`.

Local copied evidence: `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/`:
- `gflux-fork-rewrite.9qj81ize`, `gflux-syscall-work.q86p8z94`: final PTE-once
  13/17-case regression, image/fixture hashes and full logs.
- `gflux-rewrite-libraries.yx6_9wn0`: final PTE-once seven-member corpus results;
  `gflux-rewrite-libraries.dmktwcqe` retains the preceding baseline run.
- `pte-ab-2ghz.B5K5EOjj`: final fixed-frequency A/B, all 24 guest/host pairs.
- `gflux-native-path.LGc1R9`, `gflux-native-path.grAtVO`: pre-lock-frequency
  counter diagnostics; not the final timing baseline.
- `prepare-pte-audit.y7ztxlj8`: scratch source, object, disassembly and counts.
- `make-check-ne5260.log`, config and runtime hashes; `smoke-control-mpk.log`,
  `smoke-control-off.log`, `smoke-control-up.log` contain the three passing controls.

The parent evidence directory holds `run-pte-ab.sh` and
`audit-prepare-pte.py` for reproduction. They run only on the experiment host.
Frozen baseline ISO SHA256:
`e8e8eb61dd558637e4b2e015ed9882f85f59833852fee5e2031602390769388b`.
PTE-once timing ISO:
`c0d7e46aa435f708251036329b91d3cd34bd2552e98ccc82107914aec85619b1`.
PTE-once validation ISO:
`2775d0ea6af4d9cde49d595d9152db4c53ea3353f89673f21b5e850d2d95d34b`.

Earlier x13dei-5418y logs remain in the parent evidence directory: external
KVM removal interrupted that run. It was not a guest failure, and no foreign
Jailhouse/ksched experiment was modified. After user-authorized migration and
dependency installation, final tests ran on ne5260m7-5418y. Standard KVM and
the requested 2-GHz limits remain in place; the working tree is uncommitted.
