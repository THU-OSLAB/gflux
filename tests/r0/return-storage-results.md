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

## 2026-09-30: prepare runtime once in the fork transaction

This follow-up is based on `4400b1acf` with immutable execution images and the
patched Flux glibc. The September 27 configurations and measurements above
remain historical; they must not be mixed with this experiment.
Implementation checkpoint: `7ca4ad0ee`.

The preceding PT-pool change counts child-table links under the existing pool
lock, using padding in the 32-byte slot. Linking an empty directory no longer
scans all 512 entries to relocate nonexistent descendants. Populated subtree
relocation, table ownership, TLB/RCU retirement and free-time checks remain.
Its alternating six-run AE comparison measured 39.775 -> 37.554 us (5.6%).

The runtime change removes a second preparation transaction from `copy_thread`:

- Exec installs both runtime descriptors under one mmap write lock.
- The header descriptor is inherited by generic `dup_mmap`, but it has neither
  `anon_vma`, `VM_MIXEDMAP` nor writable permissions. Generic `vma_needs_copy`
  therefore skips its PTEs. The protected special mapping cannot register UFFD
  without `VM_MAYWRITE`; no userfaultfd/COW state is discarded.
- `arch_dup_mmap`, still holding the child mmap write lock, allocates a fresh
  zeroed child header and prefaults it through its mm-specific fault callback.
  This uses one direct `handle_mm_fault`, not GUP/pin/unpin, and does not enable
  retry or release the caller's lock. Normal Linux page refs/rmap remain.
- Return-state allocation now consumes the prepared header. CLONE_VM uses its
  already prepared mm without taking the mmap lock. No new readiness atomic,
  lock, R0 operation, or deferred first-child setup is introduced.
- A failed preparation cannot publish the new task. Context teardown still
  owns the header reference, and live return states still hold `mm_count`.

This differs from the earlier rejected descriptor-only/GUP experiment: the
whole prepare call and its lock acquisition are removed from task preparation,
and exec/fork own the initialization explicitly. The child never shares mutable
return targets or operands with its parent. A correctness-only check inspects
the actual native PTE/PFN and its read-only Shared-key/NX bits, in addition to
checking that the inherited PTE is absent before population.

### Clean parent-return measurement

Fixed 2 GHz, Turbo off, ne5260m7-5418y. One Linux worker on CPU3, sidecar CPU2,
backend CPU0; no simultaneous builds. Same unchanged AE ELF and patched Flux
glibc, immutable root caching and execution-image registration in both cases.
Six alternating runs, 2000 forks/run; mean of the AE reported means:

| Variant | Parent return |
| --- | ---: |
| Empty-directory optimization, old runtime preparation | 37.478 us |
| Plus transaction-owned runtime preparation | **35.842 us** |

Incremental improvement: **1.636 us / 4.4%**. The six candidate means range
35.718–35.990 us; controls range 37.134–38.266 us. The anonymous-image-policy
control in the same harness is 50.474 us and is not the optimization baseline.
This comparison does not newly measure native Linux or isolate total R0 cost.

### Diagnostic attribution caveats

Three instrumented 256-fork runs still copy exactly **24 PTEs per fork**.
Runtime preparation is about 2.53 us, and subsequent return allocation about
0.41 us. Runtime is now **inside fork_mmap**, not inside return allocation:
the new roughly 20.99-us mmap interval cannot be compared directly with the
old 18.10-us interval as if its work were unchanged. These nested, instrumented
times are attribution only; the clean AE result above determines benefit.

The direct prefault increments Linux's software minor-fault accounting in the
calling parent. The diagnostic parent `getrusage` count rises by one per fork;
that is not an additional hardware COW fault. User exception counters and the
child's first return/full-lifetime timings must be inspected separately.

The earlier per-VMA diagnostic patch greatly perturbs outer fork time. Its
intervals are not an exclusive breakdown and are not used as production costs.
It remains a diagnostic-only patch, outside the maintained Linux patch series;
the remote generic fork source was restored after its diagnostic image build.

Evidence (outer `evidence/mm-20260930/fork-platforms/`):
`gflux-immutable-fork.cqgoaj48` (PT-pool A/B),
`gflux-immutable-fork.xnlsyk45` (runtime A/B),
`fork-platforms.9jc4604z` (old runtime diagnostics),
`fork-platforms._yclxeuv` (transaction diagnostics).

### Complete lifetime and closeout

A separate unchanged `exec-image bench` fixture adds one sealed code page,
touches it before measurement and performs no extra code-page calls in the
child. Six alternating runs of 64 forks per variant, one Linux worker, same
patched glibc and image policy. Medians of per-run medians (overlapping times):

| Interval | Old runtime | Transaction-owned runtime |
| --- | ---: | ---: |
| Parent return | 37.300 us | 36.283 us |
| Child first return | 82.183 us | 81.612 us |
| Fork/exit/wait | 123.041 us | 120.920 us |

The full lifetime improves about 1.7% in this fixture, not just parent return.
It is not the AE program, not fork+exec, and not a promise of identical gains
for other footprints. Baseline evidence suffixes: `sahq5bin`, `hfhw4t6u`,
`hkytextp`, `8kmqdll5`, `w2fqnxwu`, `al6q5dkb`; candidate: `3nb_8tkf`,
`gdu5e5jj`, `bxy9kmge`, `wg4jdpmp`, `0j96ko9l`, `6pvbeheu` (all prefixed
`gflux-exec-image.` in the evidence directory above).

Final correctness image passes all 17 fork and 17 syscall-work cases, plus
crypto, crypto-soft, mixed code/data, instruction boundaries, libc-page, bash
and execution-image allocation failure injection. Actual child PTE isolation,
resident/read-only runtime mapping and populated PT-subtree relocation checks
run in the correctness image, never the performance image. Remote `make check`
passes. No Flux module or reference-repository changes, and no R0 ABI change.
This round validates MPK-on Intel SMP; it does not add an AMD or MPK-off claim.

Final regression evidence: `gflux-fork-rewrite.vutqrf6c`,
`gflux-syscall-work.4ncn3mdq`, `gflux-exec-image.7ihfo18x`, and
`make-check-runtime-transaction.log`. Exact image/runtime/fixture hashes remain
in each harness's metadata. All builds and executions were on 5418Y.

## 2026-09-30 follow-up: trust the protected Flux Domain

The trust model is explicit: R3 Flux Linux and R0 are one TCB; App is untrusted.
This follow-up removes repeated admission of trusted kernel objects rather
than removing App checks or synchronization. See README's trust-contract
inventory for retained versus diagnostic-only checks.

R0 release builds omit the 512-entry PGD template scan, repeated software
page-table walks for kernel-buffer copies and per-exception handler/stack
mapping checks. Exception layout is validated at registration. Explicit R3
context resume trusts its prepared record; asynchronous return assist retains
task/root/domain validation, performed once rather than twice. The checked
paths remain under `trusted-checks` or Rust debug assertions. Direct copies
carry an explicit unsafe mapping/ownership/lifetime contract; checked copying
is not a substitute for a pin.

R3 retains live-link/free guards but moves table construction assertions and
the empty-directory content scan under SELFTEST/DEBUG_VM. Runtime installs its
fresh, known backing with the same PTE lock, page reference, RSS, file-rmap and
`set_pte_at` admission sequence as Linux's insert_page helper. It no longer
dispatches a synthetic `handle_mm_fault`, and does not set VM_MIXEDMAP or copy
the parent's runtime PTE. The fault callback remains for normal reconstruction.

Auditing prepared contexts also found unchecked App `CLONE_SETTLS` input.
Copy-thread now rejects TLS outside TASK_SIZE before publishing it, matching
ARCH_SET_FS. This is an App boundary check, not a reason to revalidate every
trusted context at R0 resume. The syscall-dispatch fixture verifies invalid TLS
and eight private R0 operations with invalid App pointers.

### Two separate clean A/B measurements

Both use the original unchanged Flux AE `bench_multiproc.c`, `fork 1 2000`,
six alternating runs, patched Flux glibc, immutable images, one Linux worker
and fixed 2 GHz/Turbo-off on 5418Y. No builds overlap timing.

| Pair | Control | Candidate | Improvement |
| --- | ---: | ---: | ---: |
| Identical R3, R0 trust-contract changes only | 35.635 us | 34.287 us | 3.8% |
| New R0 in both, add R3 construction/runtime changes | 34.160 us | 33.598 us | 1.6% |

Do not add these paired deltas or describe them as one directly paired total.
The identical-R3 claim was checked by extracting both ISO payloads: each ELF
has SHA256 `a053e166bcc752ea4360f6c19bcf6aacaf423452cdfa9b04b0ed8bfff0c0f683`.
Primary evidence: `gflux-immutable-fork.ihjo_vs7` and
`gflux-immutable-fork.vfv4_s2a` under the outer evidence directory used above.

### Geometry and PF diagnostics (before trust-contract changes)

`fork-platforms.ju6kyzmm` records first-fork links and the application's maps.
One sample needs 1 PGD + 3 PUD + 4 PMD + 5 PTE pages, not 13 copies of each
leaf. Heap, high stack/library mappings and low runtime occupy distinct paths;
runtime alone creates the low three-level directory chain. Only 24 leaf PTEs
are copied. Moving runtime alone would not prove a saving: the zero-address
zpoline trampoline may recreate the low path on the child's first syscall.

That instrumented sample observes all 256 parent user write-protection faults
using the R0 return branch (RF preservation), zero using the local branch.
R3 entry averages 0.295 us, MM resolution 2.546 us, R3 exit 0.192 us, and return
record preparation 0.081 us. These do not include the final R0 restore/gate
cost. R0's existing exception probe samples the first 64 boot/workload faults,
not a fork-owner-filtered window; its 1016-tick median delegation body must
not be added to these means as an exact end-to-end decomposition.

### Complete lifetime, validation and limits

Six alternating 64-fork runs per image with the separate one-page/zero-child-
work fixture compare the previous transaction checkpoint to the complete new
candidate. Medians of per-run medians:

| Interval | Previous checkpoint | New candidate |
| --- | ---: | ---: |
| Parent return | 35.760 us | 37.610 us |
| Child first return | 82.796 us | 76.944 us |
| Fork/exit/wait | 121.760 us | 113.727 us |

Full lifetime improves 6.6%, but this short fixture's parent-return median
**regresses 5.2%**, unlike the original AE mean. Do not hide that result or
claim a universal parent-return speedup. This difference has not been causally
attributed; the code does not defer initialization from parent to child.
The AE and this fixture differ in workload/footprint, sample count and statistic.

All 17 fork cases and 17 syscall-work cases pass with the production R0 path
and R3 correctness checks. The explicit `trusted-checks` R0 image separately
passes fork, race, fail-nth, UFFD, UFFD fail-nth and return-storage. Native-A and
zpoline-B syscall-dispatch tests pass; A denies all eight private gates before
touching invalid App pointers. Both reject invalid CLONE_SETTLS. Crypto,
crypto-soft, mixed, boundaries, libc-page, bash and execution-image fail-nth
pass. Interactive bash console read/write and exit status pass. An initial
console invocation used incompatible --console-log/terminal options, and a
second used an explicit loader search path that missed libtinfo; both launch
errors are retained alongside the successful direct-exec test.

Remote release clippy passes with and without trusted-checks; make check also
links the diagnostic feature combinations and runs the unit/ABI tests. No
local builds, new R0 wire ABI, Flux kmod, or changes to reference Flux sources.
This validation is Intel MPK-on; physical AMD and MPK-off are not newly claimed.

Evidence suffixes (prefix `gflux-exec-image.`): baseline `a7ciw0go`, `c3fmkau9`,
`5oykrnlu`, `y0l2tgdi`, `jorjt36t`, `e3sibygn`; candidate `ynn25cwn`, `oo3en2aw`,
`iy19rxq1`, `z31asr5o`, `4ciui46x`, `bpgmkomh`. Regression directories:
`gflux-fork-rewrite.weoz0_ih`, `gflux-fork-rewrite.3hmuumyo`,
`gflux-syscall-work.6a0pzidc`, `gflux-exec-image.x6_0oqrs`,
`gflux-syscall-dispatch.9smmr5oy`, `gflux-syscall-dispatch.7371bub3`.
Console logs/config live in outer `evidence/mm-20260930/trusted-console/`.

## Local PF return and clean PT recycling

The optional switches described in the experiment below have since been
removed. Local App data-PF return is now the default implementation; see the
default-build validation at the end of this section. Historical feature names
are retained here only to identify the measured frozen images.

Starting point: `b343da238`. The attempted extra R0 exception-resume opcode
was withdrawn before building; no such interface remains. The retained
candidate uses the existing committed R3 local return, not a bare JMP.

### RF and return eligibility

RF suppresses instruction breakpoints; ordinary fault entry can save RF=1
without a debugger. POPF cannot restore RF. See the [Intel system manual](https://cdrdv2-public.intel.com/835755/253669-sdm-vol-3b.pdf).
The implementation does **not** drop RF unconditionally. With the opt-in
`local-pf-return` R0 feature, CPU initialization samples DR7 once and grants
`LOCAL_PF_RF_SAFE` only if all breakpoint enable bits are clear. Current R0/R3
has no runtime debug-register writer. External guest-debug-register manipulation
is excluded from this experiment and requires disabling the fast-return option.

`CONFIG_GFLUX_PF_FAST_RETURN` additionally requires App data PF, no TF/ptrace/
pending XOL, no context switch, no nested R3 IRQ/exception and no user-exit
work. User-exit work leaves a sticky flag even after its original TIF bits have
been consumed. Nesting evidence is CPU-local, not a larger task_struct.
The selftest build compares every accepted pt_regs with the original snapshot.
Only the scratch RF bit is normalized; the original context is unchanged.
Signals, scheduling and debugging retain the existing complete path. An R0
without permission support leaves the bit clear, which also forces fallback.

### Direct COW benchmark and gate counts

`tests/apps/cow-path.c` serializes timestamps around one faulting store. Fork,
pipe synchronization, pagemap reads and waitpid are outside that interval.
The child retains its mapping for `copy`, or unmaps it before acknowledging
readiness for `reuse`. Every sample checks actual PFNs: different for copy,
identical for reuse. Child content isolation is checked as well. Warm stores
are recorded separately. This is not a pthread/signal timing surrogate.

The first local-return-only prototype showed no useful direct-COW speedup.
Inspection then found gFlux was using generic `ptep_set_access_flags` and its
TLB flush, while native x86 does not flush this same-PFN permission upgrade.
The candidate follows `arch/x86/mm/pgtable.c` and the x86 spurious-fault helper;
PFN replacement and permission downgrades keep their existing flush protocol.

Counter-only runs of 128 stores show 129 PFs (one extra first touch of observer
storage). After subtracting the snapshot observer gate:

| Candidate case | Context resume | MM invalidation | Other counted syscalls |
| --- | ---: | ---: | ---: |
| Same-PFN reuse | 0 | 0 | 0 |
| New-PFN copy | 0 | 128 | 0 |

The sampled candidate windows had no notifications or return polls. Thus reuse
really has only the PF entry; **new-PFN copy still enters R0 for invalidation**.
With the R0 permission feature disabled, the same R3 returns through R0 again
(129 resumes); reuse still needs no MM invalidation. This tests the fallback,
not just the fast branch. TF tests perform 8 copy and 8 reuse faults with TF
armed on the store; all 16 produce exactly one post-store SIGTRAP and resume.

Final clean, uninstrumented 6-run COW A/B; 256 samples per case/run. Medians
of per-run medians, 2 GHz, worker CPU3, sidecar CPU2, backend CPU0:

| Direct store interval | b343da238 | Final candidate |
| --- | ---: | ---: |
| New-PFN copy | 3.779 us | 3.639 us |
| Same-PFN reuse | 2.929 us | 1.442 us |

### Short-fixture regression investigation

Six-run four-way controls repeated the previous parent-return regression.
Normal-layout parent medians were 35.581 us (pre-trust checkpoint), 34.902 us
(R0-only), 38.074 us (full trust checkpoint), and 37.884 us (local PF candidate).
A guest-only ADDR_NO_RANDOMIZE exec wrapper reduced variation but did not
eliminate the R3-side difference: 35.530, 33.268, 35.856 and 35.766 us respectively.
The original benchmark ELF was unchanged; no host ASLR setting was modified.

Two fixed-layout ablations retained the exact b343 R0 binary and restored the
remote source after building (with SHA verification):

- Restoring runtime's `handle_mm_fault` population had essentially no effect:
  parent 35.482 -> 35.464 us.
- Restoring old PT-pool checks improved parent 35.849 -> 33.854 us, but worsened
  complete lifetime 110.368 -> 112.996 us. This localizes the tradeoff to PT
  construction/retirement changes, not runtime population. Cache warming and
  code layout remain possible mechanisms, not a proven instruction-level cause.

The solution does not reintroduce checks: the dedicated reserve tracks clean
free pages. Generic unmap/private-return teardown clears owned entries before
TLB/RCU retirement; roots additionally scrub their borrowed kernel slots.
Fresh reserve pages still clear on allocation. Recycled clean pages do not.
Debug builds verify every allocated and freed leaf/directory page; live-link,
allocation, reference and retirement constraints remain. Slot size stays 32 bytes.

Incremental clean-pool AE A/B: 32.814 -> 30.307 us (7.6%). In its fixed-layout
short-fixture A/B, parent improves 35.496 -> 32.654 us and complete lifetime
107.474 -> 106.459 us. This removes the earlier regression direction without
restoring diagnostic checks or deliberately deferring child setup.

### Final fork and validation

Fresh six-run alternating original Flux AE `fork 1 2000` comparison:

| Platform | Mean parent return |
| --- | ---: |
| Native Linux | 30.493 us |
| gFlux final candidate | 30.179 us |

Treat this as approximate parity for this workload, not proof of zero
virtualization cost: native uses host Linux/libc; gFlux uses its Linux 6.6
architecture and patched Flux glibc, and the configurations/backing differ.
All timing is fixed 2 GHz/Turbo-off on 5418Y, with builds finished first.

Final normal-layout short-fixture comparison against b343, 6 alternating runs
of 64 forks: parent 36.781 -> 33.874 us, child first return 78.777 -> 74.072 us,
and fork/exit/wait 114.531 -> 109.652 us. These are overlapping medians from a
different fixture, not components of the AE mean.

Validation passes 17 fork and 17 syscall-work cases; crypto, crypto-soft,
mixed, boundaries, libc-page, bash, fail-nth and UFFD-minor; clean-pool content
and root-to-leaf recycling assertions; and the TF faulting-store test. Remote
make check links local-pf-return with/without trusted-checks. The local-return
candidate also passed checked-R0 fork/UFFD/return-storage tests and the explicit
no-permission fallback. Both fast-return options were opt-in at this measurement
stage; the default implementation below removes those switches.

**Known pre-existing failure:** the additional `pt-recycle.c` MADV_COLLAPSE /
fork / split stress panics in `table_slot()` on both the old b343 correctness
image and the final candidate. The old image does not contain clean recycling.
Do not report THP collapse as validated or this failure as fixed.
The reproducer and both logs are retained for a separate compatibility fix.

Evidence under outer `evidence/mm-20260930/fork-platforms/`:
`gflux-cow-path.wlvu6b82` (final COW), `gflux-cow-path.zwsyhkrb` (gate counts),
`gflux-cow-path.be4b414q` (permission fallback),
`gflux-immutable-fork.dwup8o83` (local PF AE),
`gflux-immutable-fork.lvzo3iha` (clean-pool AE),
`fork-platforms.8bgtfl4g` (fresh native comparison),
`gflux-fork-rewrite.pa_f11yn`, `gflux-syscall-work.9ehaxh19`,
`gflux-exec-image.dzp4_vys`, and `make-check-clean-pt-final.log`.
Additional outer folders `cow-debug/`, `pt-recycle/` and `pf-ablation/` retain
the debug test, known THP failure and ablation source inputs. Per-run metadata
records exact images, runtimes, fixtures and the layout-control option.

### Default implementation, without build switches

Removed the R3 PF-fast-return Kconfig entry, the R0 local-pf-return Cargo
feature, and their conditional compilation. CPU debug policy and all R3
eligibility checks are ordinary runtime correctness conditions, not alternate
compatibility implementations. The sticky exit-work marker and CPU-local
nesting sequence now exist in every build. MPK-off has a false XOL-pending
query instead of depending on the old feature guard for compilation.

Both validation and timing images build without extra R0 feature arguments;
olddefconfig removes the retired R3 option. Default-build verification passes
all 17 fork and 17 syscall-work cases, the TF faulting-store test and remote
make check. In the counted default reuse run, 128 target stores plus one
observer first-touch PF have zero context resumes, zero MM fences and zero
non-observer syscall gates. The copy run retains 128 MM fences and one legal
slow resume coinciding with a notification; it is not claimed to be gate-free.

Evidence: `gflux-fork-rewrite.xlv1ii11`, `gflux-syscall-work.6724ke37`,
`gflux-cow-path.5vlywqwz`, `make-check-default-pf.log`, and
`cow-debug/default.*.log`. These are functional/counter checks; earlier
uninstrumented performance numbers are not replaced by diagnostic timings.

MPK-off SMP also builds and passes the raw-init fault/signal/JIT/fork smoke
suite, including TF-after-PF, DF/CF, TLS/SIMD and local-return checks. The first
smoke invocation requested static-libc markers for that raw-init image, so its
wrapper reported failure despite successful guest tests; the correctly selected
raw regression suite passes in `smoke-default-pf-off-raw.log`. The earlier
invocation remains in `smoke-default-pf-off.log` for transparency.
