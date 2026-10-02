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
The reproducer and both logs are retained. The follow-up below fixes this
failure without relaxing the table-pool assertion.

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

### Follow-up: temporary PMDs during THP splitting

Based on `ec157c296`. A diagnostic-only failing build identifies the caller of
`table_slot()` as `__split_huge_pmd()`, reached through `do_huge_pmd_wp_page()`.
The supplied pointer is the stack-local `_pmd` in Linux's split path, not a
reclaimed hardware table. Linux intentionally calls `pmd_populate(mm, &_pmd,
pgtable)` before filling the withdrawn PTE page, then publishes it through
the real PMD. gFlux incorrectly treated both calls as live-link publication.

The architecture's populate helper now stores a value for destinations outside
the instance table reserve; real pool destinations still use `gflux_pt_link()`.
Only trusted R3 calls this helper. No pool assertion, owner/link accounting,
TLB synchronization or clean-page recycling rule is removed. The temporary's
previous (possibly uninitialized) contents are never read. The Linux generic
split implementation is unchanged. A selftest verifies temporary construction
before and after publication does not change link counts, and real publication
adds exactly one link.

Both 2-vCPU (one Linux CPU) and 4-vCPU (three Linux CPUs) MPK-on correctness
images now pass the unchanged 16-round `pt-recycle.c` reproducer. The new
`tests/test-oci-pt-recycle.py` records image/runtime/fixture hashes and checks
both configurations. Full fork/rewrite regression also passes all 17 cases.
These runs test correctness, not parallel THP throughput.

The first two candidate layouts independently hit a separate boot admission
false positive: `0f ae d8` / `0f ae da` inside a CALL rel32 displacement.
The byte immediately preceding each core was E8, which cannot be a prefix.
According to the [Intel instruction-set manual](https://cdrdv2-public.intel.com/671110/325383-sdm-vol-2abcd.pdf),
WRGSBASE requires F3. Immutable kernel-image admission now ignores that core
only when a known preceding byte is neither a legacy nor REX prefix, using
Linux's instruction attribute table. Such a byte breaks every prefix chain.
Unknown section edges and possible prefix chains remain conservative; WRPKRU
gate validation, APX rejection and App/JIT/page-edge scanning are unchanged.
Tests cover call displacements, 32/64-bit and reordered/segment-prefixed GS
instructions, unknown edges, WRPKRU and unchanged untrusted-code rejection.
This is not a claim that all layout-sensitive admission failures are solved.

Remote evidence under `/home/tiankaifu/gflux-validation-20260925/run/`:
`thp-diagnostic.GiN8ObS1` (original call trace),
`gflux-pt-recycle.hs9u_2x9` and `gflux-pt-recycle.ftf3c1i5` (rejected layouts),
`gflux-pt-recycle.fye7cd3v` (both configurations pass),
and `gflux-fork-rewrite.lfd3p06o` (17 cases pass).

`gflux-exec-image.iziystdd` passes crypto, crypto-soft, mixed, boundaries,
libc-page, bash, fail-nth and UFFD-minor; remote `make-check-thp.log` passes.
Local copies are under outer `evidence/thp-followup/`, including failed builds'
boot logs. No local compilation or Flux module was used.

After builds completed, six alternating uninstrumented COW runs with 256
PFN-verified stores per mode on fixed-2-GHz 5418Y give these medians of run
medians (`gflux-cow-path.mf_hufp7`):

| Direct faulting store | ec157 default | THP/prefix fix | Native Linux |
| --- | ---: | ---: | ---: |
| Actual PFN copy | 3.6485 us | 3.6335 us | 1.6740 us |
| Same-PFN write reuse | 1.4460 us | 1.4520 us | 1.0035 us |

The native column is six subsequent runs of the same executable pinned to host
CPU 3, with Linux 6.8.0-142-generic/system libc; gFlux uses Linux 6.6/patched
Flux glibc. It is a same-host reference, not a controlled virtualization-only
comparison or an interleaved native/guest experiment. Raw native output and
binary/libc hashes are in `evidence/thp-followup/native-cow.txt`.
This fix shows no material COW speedup; both guest modes remain within 0.5% of
their paired control medians. The copy case still needs further investigation.

The separate diagnostic `gflux-cow-path.2rvhgov6` records 128 copy fences and
128 syscall gates, zero context resumes, mm switches, TLB IPIs, CR3 flushes or
all-context flushes. Reuse has zero fences/syscall gates/resumes and likewise
zero TLB IPIs/CR3/all-context flushes. Both include 129 PFs (128 target stores
plus the observer storage's first touch); copy also sees one notification.
These counters rule out cross-core shootdown and all-context flushing in this
single-core window, but do not distinguish INVLPG from single-PCID INVPCID.
Do not attribute the remaining guest/native gap entirely to R0 or hardware.
Source inspection finds repeated separately locked owner/root/active-set queries
within R0's already serialized invalidate transaction; their cost is not yet
isolated from page allocation/copy, rmap and the syscall round trip.

### COW follow-up: one metadata snapshot and direct FPU ownership

Two changes are tested separately, on top of the THP/prefix fix:

- R0 invalidate obtains owner authorization, root, active mask and the next
  shootdown generation in one short slot-guard transaction, instead of five
  separate metadata acquisitions. The outer address-space lifetime lock still
  spans hardware completion. The inner guard is dropped before any remote wait;
  exact-generation ACKs and permission/range checks remain. Tests cover denied
  owners, stale handles, invalid origin CPUs, inactive origins and pending ACKs.
- R3 exception entry classifies the source using integer-only state with software
  IRQs disabled, as IRQ entry already does. It saves App XSAVE state directly
  into task-owned storage and nested kernel state into the exception frame.
  The former stack-XSAVE -> full task memcpy is removed. This is not lazy FPU
  switching: the eager save, header clearing and required restore remain.

All performance images use MPK-on, patched Flux glibc, the existing default B
path and immutable image backing. Six alternating runs, 256 PFN-verified stores
per mode, median of per-run medians, fixed 2 GHz/Turbo-off on 5418Y:

| Isolated comparison | Copy before -> after | Reuse before -> after |
| --- | ---: | ---: |
| R0 snapshot, identical R3 ELF | 3.6485 -> 3.5700 us | 1.4675 -> 1.4340 us |
| Direct XSAVE ownership, identical R0 | 3.5720 -> 3.4895 us | 1.4305 -> 1.3635 us |

Evidence: `gflux-cow-path.o0ws55vl` and `gflux-cow-path.fnqzt9z4`.
These are modest improvements, not the missing ~2 us. The snapshot pair also
has variation in reuse, which makes no invalidate call; do not attribute every
observed difference uniquely to metadata lock cost.

The `--mm-probe` observer variant enables existing phase counters only around
the target store, outside fork/pipe/waitpid. Its sample storage is prefaulted.
It is mutually exclusive with `--diagnostic` path counters and is never used
as the uninstrumented timing fixture. Three 64-store runs per image, before
direct XSAVE ownership, give these medians of run medians:

| Probe interval | Before snapshot | After snapshot |
| --- | ---: | ---: |
| `handle_mm_fault` copy resolution | 2.228 us | 2.186 us |
| Nested R0 fence round trip | 0.743 us | 0.697 us |
| R3 exception entry | 0.290 us | 0.290 us |

The fence is **inside** MM resolution, not an additional disjoint interval.
Subtracting the interval medians only suggests the scale (~1.5 us) of remaining
R3 MM work; it is not a per-sample decomposition of allocator/copy/rmap costs.
The copy window has exactly 64 one-page fences and no large-range fences.
Evidence: `gflux-cow-path.g_m9cewy`. Repacking the baseline ISO in-place initially
failed with overlapping GPT entries; the runnable baseline probe ISO was instead
rebuilt with the extracted frozen R0, the same probe R3 and the normal GRUB config.
The failed packaging log is retained; it was not a benchmark result.

#### Native Linux and stock Linux/KVM controls

The existing stock-Linux initramfs builder and platform harness now accept
`--cow-benchmark` and `--workload cow-copy|cow-reuse`, respectively. The AE fork
default remains unchanged. The same COW executable is used by all three
platforms; the native and stock-KVM libc/kernel hashes match. QMP pins the stock
Linux vCPU to host CPU 3 **before** execution, with QEMU backend on CPU 0.
gFlux additionally uses its required sidecar on CPU 2. Six alternating runs:

| Faulting store | Native Linux | Stock Linux/KVM | gFlux final |
| --- | ---: | ---: | ---: |
| Actual PFN copy | 1.6585 us | 1.6800 us | 3.4915 us |
| Same-PFN reuse | 0.9815 us | 1.1115 us | 1.3530 us |

Evidence: `fork-platforms.8q4a__mb` and `fork-platforms.i49opmfu`.
Stock Linux defaults to one possible CPU and may remove x86 SMP LOCK prefixes.
A separate three-run KVM control with 24 possible CPUs, one online CPU and
`noreplace-smp` gives copy median **1.828 us** (`fork-platforms.qrhckbu2`). This
does not close the gFlux gap. Host KVM EPT and VPID parameters are both enabled;
this is not a measurement proving zero VM exits. Linux/KVM uses the host's
6.8 kernel and native libc; gFlux uses its 6.6 architecture/patched glibc, so the
remaining difference is not a pure measured R0 tax. This workload does establish
that running in an ordinary guest does not inherently make COW this slow.

Original AE `fork 1 2000`, six alternating runs against the THP/prefix baseline:
mean parent-return latency **30.4609 -> 30.3140 us**; anonymous-code control on
the final image is **42.0959 us** (`gflux-immutable-fork.mkn7c0x_`). The ~0.5%
change is not a convincing end-to-end fork gain. No reference AE source was edited.

The remaining priority is the real-copy MM path: allocation/copy, PTE publication,
rmap/accounting and the R0 fence boundary. The fixture faults an anonymous NX
data page, not an executable rewrite mapping; its single-core counter window has
no remote TLB IPI. Do not label all of the gap as lock contention, rewrite,
hardware delivery, or page memcpy without isolating those costs.

The extended `cow-debug` fixture checks both plain and TF faulting stores with
XMM15 sentinels: 16 copy + 16 reuse operations preserve SIMD and generate exactly
16 post-store traps. Evidence: `cow-owner-debug.qZXAoVqr`. R0 unit tests pass 86
cases, including the three new authorized-snapshot tests (`cow-snapshot-unit.log`).
Local copies of this round's evidence are under outer `evidence/cow-followup/`.

Final-image regression: 17 fork cases (`gflux-fork-rewrite.0xbsvqff`), 17
syscall-work cases (`gflux-syscall-work.tntg8myz`), both THP CPU configurations
(`gflux-pt-recycle._kfyw9hf`), remote `make-check-cow-owner.log`, and MPK-off SMP
raw-init fault/signal/JIT/fork/FS/SIMD smoke (`smoke-cow-owner-off.log`) all pass.
The smoke harness intentionally terminates QEMU after its pass markers; the
SIGTERM in that log is its normal bounded completion, not a guest failure.
Final path counters (`gflux-cow-path.96lyag9f`) confirm copy=128 fences/128
syscall gates and reuse=0 fences/0 gates, with no context resumes, mm switches,
TLB IPIs, CR3/all-context flushes, notifications or polls in either window.
Each window contains 129 PFs including the observer's one storage first touch.

### COW phase attribution and static-kernel code generation

Starting from `74bc14126`, the test host remained `ne5260m7-5418y`. Its CPU 3
minimum frequency had externally returned to 800 MHz (maximum 2 GHz); before
measuring, CPUs 0/2/3/4/5 were restored to min=max=2 GHz, with Turbo still off.
No builds overlap performance timing.

`tests/r0/cow-phases-experiment.patch` is diagnostic-only and is **not** in the
maintained Linux patch series. Apply it to an isolated source mirror with
`CONFIG_GFLUX_MM_PROBE=y`, build/freeze the diagnostic ISO, then reverse it
before production builds. `tests/test-oci-cow.py --mm-probe` observes only the
faulting store; all reported intervals below have 64 successful PFN-verified
copy faults per run. Both harness image arguments pointed at the same image:
the six runs are repetitions, not an A/B comparison.

The initial three-phase diagnostic (`gflux-cow-path.bobpi1rf`) gives medians
of six run medians:

| Interval | Time | Nesting |
| --- | ---: | --- |
| Allocate and copy | 0.5200 us | Includes the page-copy probe |
| Page copy itself | 0.1780 us | Inside allocate/copy |
| Install and account | 1.6105 us | Includes the R0 fence probe |
| R0 fence round trip | 0.7070 us | Inside install/account |

An expanded diagnostic (`gflux-cow-path.5_ipv4xf`) measures old-PTE clear/flush
at 1.0000 us and new-page publication (rmap + LRU + PTE install) at 0.3765 us.
Its nested R0 fence is 0.7190 us. Adding those probes increases the measured
install/account interval to 1.8120 us: approximately 0.2 us of observer effect
is visible. Do not add nested intervals, subtract independent medians as an
exact decomposition, or call all of the former ~1.5 us remainder "memcpy".
Page copying is not the dominant interval in this fixture.

#### Retained change and rejected experiment

The native ELF is statically linked, but its PIC compilation retained ELF
semantic interposition assumptions. Kernel-only `-fno-semantic-interposition`
allows same-translation-unit optimization without changing PIC addressing,
the weak-per-CPU scheme, R0 or module flags. The [GCC option documentation](https://gcc.gnu.org/onlinedocs/gcc/Optimize-Options.html)
explicitly excludes weak symbols from the option's effect. No Kconfig toggle
or R0 interface is added; the compiler flag uses the normal `cc-option` guard.

Six alternating uninstrumented runs, 256 verified stores per mode:

| Comparison | Copy before -> after | Reuse before -> after |
| --- | ---: | ---: |
| Disable semantic interposition (retained) | 3.4915 -> 3.3965 us | 1.3595 -> 1.3525 us |
| Additionally allow string builtins (rejected) | 3.3870 -> 3.3855 us | 1.3915 -> 1.4375 us |

Evidence: `gflux-cow-path.jneitl6c` and `gflux-cow-path.ppfbqk56`. Every copy
run with the retained flag is below every paired control run. This establishes
a modest code-generation benefit, not that one particular inline caused the
entire gain. The second experiment removes two out-of-line memset calls from
exception entry but does not improve copy COW and regresses reuse about 3.3%;
it was withdrawn. The existing global `-fno-builtin` remains unchanged.
No SIMD register instructions were found in the second candidate's memory,
rmap or exception object disassembly; it was rejected for results, not retained
on the assumption that fewer calls must be faster.

Original AE `fork 1 2000`, six alternating runs with patched glibc and the same
immutable backing: **30.1127 -> 29.8294 us**, about 0.94%; run distributions
overlap. The candidate's anonymous-code control is 41.7327 us. This is a small
fork improvement, not a resolution of the remaining COW gap. Evidence:
`gflux-immutable-fork.t0_dim_1`.

#### VM-exit check, not a timing experiment

`cow-exits.ndRVYfim` records `kvm:kvm_exit` only for the launched supervisor and
its descendants, through `perf record -- gflux-env run-bundle`. The run verifies
256 copied PFNs. It includes firmware/boot, device setup and teardown; aggregate
counts must not be called COW counts. Most EPT violations occur at R0 `memset`
during boot RAM initialization. After the first R3 instruction address appears,
the trace contains no CR_ACCESS, INVLPG or INVPCID exits. Of 12 EPT violations
in that later portion, nine resolve to virtio PCI status/read/notify functions;
the remaining three are the R0 MSI-X read path in `gflux_syscall_dispatch`,
confirmed against the exact ISO-extracted executable and its disassembly.
This run does not support a hidden per-COW TLB-instruction VM exit explanation.
External-interrupt, device and other exits remain; do not claim the VM has none.
No lost-event marker was observed, and tracing latency is excluded from all
performance tables.

The temporary MM instrumentation was removed locally and remotely before the
production builds; hashes of all three restored source files match. Local
evidence is under outer `evidence/cow-phases/`. No host kernel/module switch,
Flux kmod, reference-AE edit or local compilation was performed.

Final validation passes: 17 fork cases (`gflux-fork-rewrite.u8shnynv`), 17
syscall-work cases (`gflux-syscall-work.dcl144d7`), THP on one/three Linux CPUs
(`gflux-pt-recycle.mnmaht4l`), eight immutable-image/libc/crypto/UFFD cases
(`gflux-exec-image.v3b4lgfa`), and plain/TF COW SIMD preservation
(`cow-nointerpose-final.xUNkfyaY`). Remote `make-check-cow-nointerpose.log`
passes. MPK-off/large-PIC SMP also builds and passes the bounded raw-init
fault/signal/JIT/fork smoke (`smoke-cow-nointerpose-off.log`). These are Intel
5418Y results, not physical AMD validation or a Flux-kmod test.

The control and retained performance ISOs contain identical R0 executables,
verified by extraction and byte comparison: SHA256
`9c6c8e680e214cfe15a498eacdbc77da9d950182e33845e05415ae107127a520`.
The retained timing artifact is `cow-nointerpose-perf.iso`; the separate
`cow-native-codegen-perf.iso` is the rejected builtins experiment, not the
final implementation. All source-side MM diagnostic hooks are absent.

### Exact self-only private fences bypass the publisher coordinator

After `74fbace7f`, R0 treats an exact current-CPU-only private residency snapshot
as a local operation before acquiring `TLB_COORDINATOR`. It still executes the
normal PCID/generation-aware invalidation; the address-space lifetime lock and
hardware-IRQ exclusion remain in force. No remote descriptor is published and
the executing CPU cannot concurrently retire itself. Masks containing any remote
bit are not pruned to qualify for this shortcut. Shared/kernel scopes, stopped
worker filtering and all remote ACK handling keep the coordinated path.
Borrowed active_mm users remain represented in the original target snapshot.

A boot selftest deliberately holds the coordinator while performing a private
local fence, and verifies that online CPUs' request generations do not change.
It exercises the conservative cache-miss fallback; the existing R3 private-PCID,
cross-core, shared-kernel and borrowed-root tests validate the other paths.
`tests/smoke-r0.sh` requires the new pass marker.

Six alternating 256-store runs on fixed-2-GHz 5418Y, with the same frozen R3 ELF:

| COW mode | Control | Local fence shortcut |
| --- | ---: | ---: |
| Actual copy | 3.4175 us | 3.4005 us |
| Same-PFN reuse | 1.3495 us | 1.3485 us |

These are medians of run medians. The copy difference is about 0.5%, with
overlapping run distributions, **not a convincing single-core speedup**.
Removing the global serialization dependency is proven by the held-lock test;
multi-mm throughput gains have not been measured. This experiment does not
identify the uncontended coordinator as the main COW bottleneck and does not
remove the R0 invalidation syscall or weaken page-reuse ordering.

Evidence: `gflux-cow-path.77gcedoj`, `local-fence-unit.log` (86 unit tests),
`make-check-local-fence.log`, `gflux-fork-rewrite.cuxosdn1` (17 cases),
`gflux-syscall-work.bsrqxa74` (17 cases), `gflux-pt-recycle.8g4sbh2h`
(one/three Linux CPUs), and `smoke-local-fence-off.log` (MPK-off SMP).
All regressions pass. Frozen payloads extracted from the prior accepted ISOs
were used, not the rejected builtins experiment's build-directory artifact.
Local evidence is under outer `evidence/local-fence/`.
