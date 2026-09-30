# Immutable execution-image prototype — 2026-09-25

Historical report for the initial post-rewrite conversion. The current
implementation prepares backing before publication and removes the checkpoint
API described below. See [the 2026-09-28 report](prepared-image-results.md).

Experimental prototype introduced in `3c0842e06`, following the fork changes
after `249d80e24`. The user approved a sealed-file-only prototype with visible
backing-file identity changes. **This is not a transparent general ELF/DSO
replacement.** `CONFIG_GFLUX_EXEC_IMAGE` defaults off and requires MPK,
MEMFD_CREATE and SHMEM. No R0 ABI or hardware mechanism changed.

## Implemented ownership model

- Rewrite records use a refcounted block. Fork shares that block and copies
  only a per-mm live bitmap. Committed unmaps clear private bitmap bits and
  need no allocation; a subsequent publisher compacts/detaches before writing.
  Empty replacement checkpoints retain the epoch, preventing residual-reader
  ABA when later code is published.
- Eligible, freshly created non-fixed private RX mmaps are rewritten/validated
  through the existing pipeline, then converted to an internal sealed shmem
  execution image. All source seals WRITE/GROW/SHRINK/SEAL are required.
  The VMA must exactly match the new range, with no existing UFFD registration,
  special/huge/locked/shared mapping. Conversion is bounded to 4096 base pages.
  Mutable files, ordinary unsealed ELF mappings, JIT/mprotect publication and
  fixed/populated mappings retain their existing page-backing paths.
- The image uses normal shmem fault/COW/UFFD operations. Linux creates a new
  file-backed VMA and decides whether to copy its PTEs during fork. There is
  **no change to vma_needs_copy and no manual clearing of anon_vma**.
- An RCU-protected PFN/virtual-address binding lets fault admission recognize
  the immutable validated pages without decoding them again. Before release,
  bindings are removed; pins survive the RCU grace period and are released in
  workqueue context. This prevents recycled PFNs from inheriting old approval.
  The deferred release holds no mm/root capability.
- When protection changes, existing FOLL_WRITE/rewrite admission makes the
  affected pages private first. The VMA then returns to its original source
  file, preserving file offsets and anonymous-rmap indices. This keeps later
  MADV_DONTNEED/refault behavior tied to the original bytes. Other processes'
  images and record views remain unchanged.
- Edge validation can read immutable backing when a child has not populated
  the neighbouring image PTE yet. It does not fault an application page while
  holding the validation locks or substitute backing for a private COW view.

Internal-image names/inodes appear in `/proc/maps` until conversion back to
the source mapping. The prototype does not promise transparent map_files/file
identity semantics, cross-exec/global deduplication, arbitrary mutable-file
snapshot invalidation, huge-page images, or production resource accounting.
It also does not avoid the first rewrite: it currently copies already-admitted
bytes to the new backing. These are explicit prototype limits.

## Controlled fork and child-work experiment

ne5260m7-5418y, 2 GHz fixed CPU policies, Turbo off, MPK-on. Two vCPUs:
sidecar on host CPU2, one online Linux worker on CPU3; backend CPU0, 1 GiB RAM.
All C/Rust builds are remote, with 16 jobs. There was no compilation during
timing, no Flux module, no 225H use and no host-kernel change.

Same diagnostic ELF/runtime and shared-record implementation for both images;
only the image feature differs. The fixture maps a sealed 512-page (2 MiB)
code region at a nonzero file offset. Each page contains a getpid/return
function plus NOP padding. The parent executes every page before timing.
Three alternating blocks, two runs each: six runs/384 forks per configuration.
No per-PTE/MM probe, path-stat ioctl or boot selftest is enabled in these images.

Microseconds, medians of per-run medians:

| Child code pages executed | Feature | Parent fork return | Child first return from fork | Child work | Fork through child work, exit and parent wait |
| ---: | --- | ---: | ---: | ---: | ---: |
| 0 | Off | 83.215 | 123.067 | 0.040 | 228.542 |
| 0 | On | 65.532 | 106.037 | 0.040 | 177.656 |
| 1 | Off | 80.279 | 119.012 | 2.353 | 227.381 |
| 1 | On | 61.810 | 101.299 | 7.642 | 186.490 |
| 512 | Off | 90.115 | 130.340 | 603.888 | 855.492 |
| 512 | On | 72.422 | 112.300 | 535.755 | 764.444 |

For one child code page, parent return improves about 23%, complete fork/work/
exit/wait about 18%, **but first-touch child work gets slower**. The all-page
loop improves in this fixture too, but it includes two getpid calls per page
and cache/placement effects; it is not an isolated instruction-fetch result
or a guarantee for all code footprints. Rows are separate workload runs;
individual interval medians must not be added.

Initial mmap/rewrite/publication still takes roughly **255–260 ms** for this
NOP-heavy 2-MiB region, in both versions. Parent warmup is roughly 346–354 us
off and 564–587 us on. These setup costs are reported, not hidden inside a
claim of faster initial exec. No fork+exec or normal-ELF speedup is claimed.

## Validation

- New cases pass: parent/child private modifications, split mappings/nonzero
  offsets, parent unmap without losing child records, original-source refault,
  closed source FD with the parent mapping gone, and an unsafe sealed WRPKRU
  payload remaining SIGILL in the image-backed child.
- UFFD minor registration and CONTINUE pass through the normal shmem path;
  the test verifies that the image PTE is absent before the access. Existing
  mutable-file truncate/refault behavior also passes its negative control.
- 128 allocation-failure positions pass with recovery after every iteration.
  The final run records 12 mmap failures, 9 successful old-path fallbacks,
  107 converted mappings. Failed optional preparation leaves the original RX
  mapping intact; a failed destructive replacement concerns only this mmap's
  unpublished range and returns an error to its caller.
- All 16 existing fork/rewrite/UFFD/protection cases and 17 syscall-work cases
  pass with the feature enabled. Feature-off controls pass too.
- MPK-on SMP, MPK-off SMP and MPK-on UP smoke pass. The new record selftest
  verifies shared storage, independent discard, detachment, compaction and
  retention of empty-checkpoint epochs. Final make check passes (82 R0 tests,
  22 env tests, five diagnostic link combinations and C/ABI/PTE checks).

Early tests caught a missing cold-edge backing read and a fixture missing
O_NONBLOCK on its userfaultfd; both were fixed, not skipped. Physical AMD,
long-duration stress, NUMA policy combinations and all UFFD/JIT interactions
are not certified by this prototype.

## Evidence

Raw data and exact final benchmark ELFs/source:
`/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/exec-image/`.
`exec-image-final-ab.log` lists the final 18 result directories in execution
order (each has two repetitions); earlier exploratory samples remain separate.

- Final benchmark ELF: `a1c42cfb583d1ec4064f70ac8c55e7808131cbf9bf79ec211738af984c5536dd`.
- Feature-off timing ISO: `ff880758673ecb16d88e0f532d14c0fe3f8dfb8c932335be772d36cf9a3509e3`.
- Feature-on timing ISO: `f25ba8961964bd2960dba8c1d82308014b8a0604ba92b4e2d88b41929e9d3dab`.
- Validation ISO: `ff282524f26d4aaab1ba3f0722c354144e0a9b0ba9f190609d592d65c6e04044`.
- Feature tests: `gflux-exec-image.3wtk7tym`, `gflux-exec-image.7kq9wi7k`
  (off), `gflux-exec-image.no6nxwih` (unsafe/fail-nth).
- Existing suites: `gflux-fork-rewrite.rzur0hre`, `gflux-syscall-work.xc848pok`.
- `make-check-exec-image-final.log`, `smoke-image-control-{mpk,off,up}.log`.

## R0 attribution remains open

This prototype does not establish that R0 is cheap or that all remaining fork
cost belongs to R3. Current R0 code still validates 512 PGD slots while holding
the global root registry lock, scans slot allocation, repeatedly acquires inner
slot locks within an outer MM transaction, and takes the TLB coordinator even
for local-only invalidation. Those are concrete optimization candidates.

Earlier near-linear independent-mm **mprotect** results do not exonerate the
**fork/create/destroy** root-registry path. Prior root-registration roundtrip
was about 3486 ticks/1.74 us at its median, including the R3 wrapper and gate;
that is not a complete R0-exclusive fork profile. Count all operation/gate/
fault/IRQ entries in the parent-return window, then split registry/slot/
coordinator waiting, validation, local invalidation and remote completion.
The older non-fork RO mprotect regression is not declared resolved by these
sealed-code experiments.
