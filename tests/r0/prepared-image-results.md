# Execution backing before publication — 2026-09-28

The next stage supports explicitly immutable roots with the project's patched
glibc. See the [September 29 report](immutable-glibc-results.md); the sealed-only
scope and measurements below describe the previous checkpoint.

This implements stages 1–2 of the [execution-image design](execution-image-design.md),
on top of `5b6cd9ce1`. It does **not** expand eligibility beyond sealed sources,
enable the feature by default, or make ordinary ELF/libc use this path.

## Implementation and fork contract

The old image prototype first created an anonymous execution snapshot and
then copied it into shmem. The new path is:

1. Create the fresh source VMA read-only and non-executable. Check existing
   sealed-file eligibility; publish the range's uaccess/GUP exclusion.
2. Read the sealed source into private kernel storage. Analyze B/zpoline and
   MPK patches, validate their final overlay and executable neighbors, and
   create detached rewrite records. Reserve destination record capacity now.
3. Copy the prepared bytes into unexposed shmem, freeze contents/size, and
   check that frozen backing equals the checked byte stream. Only then
   publish PFN/VA bindings. There is no application FOLL_WRITE snapshot.
4. Under the mmap writer, recheck source identity/offset, no anonymous COW,
   UFFD state and eligibility; retain source permissions/LSM checks. Replace
   the fresh range with private RX shmem, then append the prepared records
   without allocation. Remove the old whole-mm checkpoint/restore API.

Fork does not repeat this analysis, decode, image copy or permission admission.
Normal Linux `vma_needs_copy()` can omit execution PTEs because there is no
`anon_vma`. File references and shared rewrite records survive in the child;
the existing per-mm live bitmap is still copied. This is not an O(1) claim
for all fork work. Faults reuse the immutable PFN/VA binding, without decoding
the image again. UFFD exceptions, lifetime references, private write/COW and
TLB invalidation remain necessary. Ordinary anonymous mappings retain their
PTE checks; no generic PTE-copy rule was bypassed.

The basic test executes all three image pages in the parent, checks zero
anonymous image RSS, forks, and checks **all three child PTEs are absent before
the first code access**. It then checks private modification, split offsets,
parent unmap, surviving child records, original-source DONTNEED/refault and
unchanged source bytes. Final eligibility also establishes that preparation
did not leave an anonymous source VMA; the RSS test alone would not prove the
absence of transient anonymous copies.

## Controlled performance result

ne5260m7-5418y, fixed 2 GHz/Turbo off, MPK-on/B/compact, one online Linux CPU
on host CPU3 plus sidecar CPU2, backend CPU0, 1 GiB VM. All builds on 5418Y,
16 jobs; no compilation during measurement. No Flux module or host-kernel
change. Production timing builds disable selftests, path/MM probes and fault
injection. Both variants use the same current sources and diagnostic ELF;
only `CONFIG_GFLUX_EXEC_IMAGE` differs.

512 sealed code pages (2 MiB), getpid/return plus NOP padding per page, nonzero
file offset. Parent executes all pages before fork. Three alternating blocks,
two runs per block: six runs / 384 forks per variant and child-work size.
Each table entry is the median of six per-run medians, in microseconds.

| Child pages | Image | Parent fork return | Child fork return | Child work | Fork→work→exit→wait |
| ---: | --- | ---: | ---: | ---: | ---: |
| 0 | Off | 70.197 | 110.378 | 0.040 | 203.136 |
| 0 | On | 55.507 | 95.798 | 0.040 | 159.000 |
| 1 | Off | 69.688 | 109.246 | 2.289 | 202.436 |
| 1 | On | 54.553 | 94.243 | 7.108 | 168.216 |
| 512 | Off | 68.869 | 108.248 | 592.348 | 796.276 |
| 512 | On | 53.602 | 93.806 | 504.408 | 697.072 |

For one child page, parent return improves **21.7%**, full lifetime **16.9%**,
but first-touch child work rises from **2.289 to 7.108 us**. Full-page child
work includes two getpid calls per page and cache effects, not just instruction
fetch. Interval medians must not be summed.

Initial mmap/rewrite/publication for the one-page-child group is **115.951 ms
off vs 111.562 ms on** (3.8% better). Parent warmup is **342.368 vs 542.383 us**.
Other groups show 116.36–116.43 ms off vs 110.33–111.65 ms on. Thus removing
initial anonymous-page work does not eliminate the large B decoder/scan cost.
Do not compare these setup numbers causally against the September 25 prototype:
other rewrite/code-model/return-path optimizations happened between them.
This experiment compares the current anonymous path with current image backing,
**not** old post-conversion images against new pre-publication images.

No new normal-ELF Flux AE fork speedup or Linux-gap closure is claimed. The
ordinary executable pages responsible for that gap still need loader and
source-file/VMA integration. Silently admitting mutable ELF through the sealed
path would lose truncate/invalidation and other file semantics.

## Validation and failures investigated

- Six image cases pass: basic, mutable fallback, source-FD closure, unsafe sealed
  bytes, UFFD minor/CONTINUE, and ordinary-file noexec fallback. All five
  feature-off controls also pass (UFFD minor requires the image backing).
- 128 allocation failure positions: **5 mmap failures, 10 legacy fallbacks,
  113 image mappings**, with successful recovery after all 128 attempts.
  Records are not published before the fallible replacement. Resource failure
  before replacement can use legacy admission; validation failure fails closed.
- All 17 fork/rewrite/UFFD cases, 17 syscall-work cases and final `make check`
  pass, exercising the common analyzer and shared-record refactor.
- The first noexec fixture incorrectly tried to bind-mount an internal memfd
  and failed EINVAL before the mmap under test. It now uses a real noexec tmpfs
  file to test ordinary-file fallback, **not** an eligible sealed image's LSM.
- First performance-on build had stale configuration-dependent objects: its
  `.config` enabled the feature but `gflux_sys_mmap` lacked the call entirely.
  The configuration dependency timestamp was stale. After explicitly updating
  that dependency, rebuild/disassembly and runtime mapping assertions passed.
  Failed runs and temporary diagnostic builds are excluded, not averaged in.
  The exact underlying timestamp behavior was not independently isolated.

## Reproduction and evidence

Build `tests/apps/exec-image.c` on 5418Y with
`cc -O2 -Wall -Wextra -Werror -pthread`; use the test rootfs's native runtime.
Run `tests/test-oci-exec-image.py` with env/image/rootfs/virtiofsd paths and
`--case bench --pages 512 --child-pages {0,1,512} --cpus 2 --repetitions 2`,
using `--expected-image 0` for off and `1` for on. The harness asserts fixed
2 GHz host policies, records artifact hashes and preserves its exact fixture.

Raw evidence is under
`/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/prepared-image/`.
`prepared-perf-ab.log` lists all 18 final timing directories in order.

- Off ISO: `d38a19069b62672835b74be0dcfa15b9469a27e0e1d47fbae3a98c9f04d73bb1`.
- On ISO: `c004e46ab276b29e60384e747faa75784fb68d7438f897adf6bf7aa3fa4a14fd`.
- Validation ISO: `1251609b45a535a04f910c1f5b3d511710434cde09cdddd93a341d10b250c87b`.
- Fixture ELF: `e1ffd39f62a7e378d024bfea1622a2d751f0a8409c2ffa3e9f2359d33a723910`.
- Image correctness: `gflux-exec-image.r18x5vrs`; allocation injection:
  `gflux-exec-image.vvekzj3f/0-fail-nth` (same directory retains the failed old
  noexec fixture; it is not claimed as an all-pass run).
- Final fork suite: `gflux-fork-rewrite.a8raucxo`; syscall suite:
  `gflux-syscall-work.itmt1h9a`; feature-off: `gflux-exec-image.vjmzf5uw`;
  `make-check-prepared-image-final.log`.

Physical AMD, general mutable-ELF integration, long-duration concurrency,
NUMA/memcg semantics and every UFFD/JIT combination remain unverified.

## Loader entry follow-up (not a new performance result)

Fresh `MAP_FIXED` replacements and subranges of merged source VMAs now use
the same sealed image path. The first mmap retains Linux replacement and
`MAP_FIXED_NOREPLACE` error semantics; image construction operates only on
that successfully mapped range. Eligibility and final revalidation account
for the subrange's file offset. Neighboring source mappings are untouched.
File offsets must fit the signed file-size domain before byte arithmetic.

The new `fixed` case models a loader reserving three file pages and overlaying
the middle page with RX. It checks source neighbors, offset preservation,
NOREPLACE/EEXIST, parent/child isolation and absent inherited image PTEs.
All seven image cases passed in `gflux-exec-image.ytdkbf2p`. This is still
sealed-only, not evidence of ordinary libc using shared image backing.
After tightening the file-offset bound, final basic/fixed and all 128
allocation-failure positions also pass in `gflux-exec-image.xjvkgiwy`.
The performance table above predates this follow-up and is not remeasured.
