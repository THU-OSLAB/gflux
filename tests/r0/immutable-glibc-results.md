# Read-only patched glibc execution images — 2026-09-29

This extends the [prepared-image prototype](prepared-image-results.md) to
explicitly immutable, read-only virtiofs roots, including the main ELF,
interpreter and shared libraries. It remains opt-in (`CONFIG_GFLUX_EXEC_IMAGE`),
not a claim of transparent support for arbitrary mutable library files.

## Runtime and contract

The runtime is the project's **modified Flux glibc**, not host/system glibc.
`third-party/glibc` at `4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8` was rebuilt on
ne5260m7-5418y using `scripts/build-glibc.sh`, 16 jobs. The bootstrap init was
then relinked with that installed Flux libc. No Flux target executable was
run on the host. The original AE benchmark source was compiled unchanged on
5418Y; its dynamically linked ELF is identical in the two measured variants.

The isolated root is
`/home/tiankaifu/gflux-validation-20260925/patched-rootfs-20260929` on 5418Y.
It contains matching patched runtime files in `/gflux-runtime` and the normal
loader/library paths, plus test programs and bash. The reference AE repository,
existing playground and original validation root were not rewritten.
After all VMs stopped, the published library copies and library directories
were also set to mode 0555 on the host (build/install outputs remain writable).
The libc content hash is unchanged. Guest write protection is enforced by
the read-only export/mount, not merely these host mode bits.

OCI opt-in:

```json
{
  "root": {"path": "/path/to/prepared-root", "readonly": true},
  "annotations": {"org.gflux.exec-image": "immutable-root"}
}
```

This is a host publication promise: do not modify the exported tree in place
while its VM exists. Env selects immutable caching and enforces a read-only
export; OCI init mounts read-only and registers that exact virtiofs mount.
R3 requires CAP_SYS_ADMIN, a mount-root directory, and read-only superblock
and mount. Registrations pin at most 16 mounts for the VM lifetime, not one
object per fork. Unregistered, nested or mutable exports are not approved by
path/name inference. A guest read-only bind alone does not prove immutability.
External privileged host writers are not excluded by an in-guest permission
check; the explicit host contract remains necessary.

This mode preserves the root's preinstalled patched libc/loader, rather than
covering them with bootstrap bind mounts. Unannotated bundles retain the
existing Flux runtime-overlay behavior. Writable application directories
remain separate mounts. `org.gflux.hostfs.root-cache=immutable` can select
the same cache policy **without** registering execution images.

## Implementation

- Fresh mmap now supports fixed replacements and a segment inside a merged
  source VMA. Source offsets and MAP_FIXED_NOREPLACE errors remain Linux-owned.
- Binfmt's new, not-yet-running mm has a separate preparation entry for its
  executable VMAs. A failed destructive replacement aborts exec. Public
  mprotect does not use that entry; existing writable/anonymous or unsupported
  VMAs fall back to ordinary admission.
- Source bytes are copied/analyzed/rewritten privately, then frozen and
  published as ordinary private shmem execution pages. Fork inherits backing
  and shared records; it does not re-decode these bytes or copy ordinary
  refaultable execution PTEs. First-touch child faults still have a cost.
- Switching back to private writable memory restores **both the source file
  and its original fault operations**. Retaining shmem VM operations for a
  virtiofs source would be wrong after DONTNEED. Per-VMA private state or an
  `open` callback is excluded from this initial source-restoration model.
- No R0 ABI, generic Linux MM patch, kmod or virtualization configuration changed.

## Fork result with matched caching

5418Y, fixed 2 GHz, Turbo off, MPK-on/B/compact. One online Linux CPU on host
CPU3, sidecar CPU2, backend CPU0, 1 GiB VM. Frozen production ISO has no
selftests, fault injection or path/MM instrumentation. No compilation during
timing. Both variants use the same ISO, benchmark ELF and freshly rebuilt
patched glibc. Both host exports use immutable caching; only image registration
is enabled in the optimized variant.

Original Flux AE `bench_multiproc.c`, arguments `fork 1 2000`, six alternating
runs per variant (12,000 measured forks each). AE reports **mean parent fork
return TSC ticks per run**, not a per-operation median or full lifecycle.

| Aggregation, microseconds | Anonymous backing | Shared execution images |
| --- | ---: | ---: |
| Median of six AE run means | 55.727 | 41.231 |
| Mean across all six AE runs | 57.811 | 41.207 |
| Range of AE run means | 55.112–68.727 | 40.265–42.032 |

The median-of-run-means reduction is **26.0%**. The first baseline run was
68.727 us; it remains in the raw data and aggregate mean. Its cause was not
independently isolated. No sample was discarded. An earlier experiment used
auto caching for baseline versus always caching for images and is retained
only as exploratory evidence, not the final matched-cache result.

A separate diagnostic fixture measures complete fork→child exit→parent wait.
It includes one sealed code page in both variants and no explicit child code
loop. Six runs / 384 forks per variant; medians of per-run medians:

| Interval, microseconds | Anonymous runtime backing | Shared runtime backing |
| --- | ---: | ---: |
| Parent fork return | 54.699 | 42.468 |
| Child first fork return | 87.339 | 87.229 |
| Fork through child exit and wait | 148.029 | 126.312 |

Full lifetime improves **14.7%**, while the child-return result is effectively
unchanged: lazy reconstruction offsets some of the parent-side gain. Do not
sum interval medians or mix this ELF/statistic with the original AE result.
No new same-runtime Linux measurement is claimed: Flux glibc cannot execute
its fixed-address gates on the host. The remaining fork gap is not declared solved.

## Compatibility checks and limits

- Actual patched libc mapping has zero anonymous RSS. A duplicate real libc
  execution segment retains absent child PTEs before first access, getpid
  works, private modification stays child-local, and full-segment DONTNEED
  refault restores original source bytes and subsequent execution.
- Opening the source libc for write returns EROFS. Registration is idempotent;
  a writable mount, invalid fd, and unprivileged caller are rejected.
- Ten image/policy cases pass, including fixed/subrange, source-FD closure,
  unsafe bytes, mutable fallback, noexec and UFFD minor. 128 failure positions
  produce 5 mmap errors, 10 safe fallbacks, 113 images, with recovery after every
  iteration. Unregistered read-only libc retains the old path and also passes.
- Direct bash exec (using the patched standard PT_INTERP/runtime paths), command
  substitution, pipe/read and background wait pass. All 17 existing fork tests,
  17 syscall-work cases and final `make check` pass.
- A rebuilt feature-disabled image also passes libc, basic and fixed cases;
  it does not silently require the experimental feature for existing bundles.
- **Compatibility limit at this September 29 checkpoint:** re-admitting an arbitrary single libc
  code page can fail ENOEXEC when the page ends in an incomplete instruction.
  The initial partial-page test exposed this and is not counted as passing;
  the final libc COW/refault test uses full ELF-segment instruction boundaries.
  The September 30 follow-up below fixes the tested single-page case without
  claiming a general solution for every decoder boundary.
- `/proc/maps` still exposes internal-image identity. Mutable-file invalidation,
  transparent map_files identity, every JIT/UFFD combination, resource-accounting
  policy, long-duration stress and physical AMD validation remain outside this result.

## Evidence

Local copies: `/home/oslab/flux-gr3/evidence/mm-20260929/immutable-glibc/`.
Remote artifacts: `/home/tiankaifu/gflux-validation-20260925/` on 5418Y.

- Patched libc SHA-256: `c25e2ca40f3dd542eb6db39632f631d5613d7cf186a794c2b376da02ebc2a2b7`.
- Patched loader: `a34890b3f3fde8f21234611835162b1a91d5ef7718f1a8eeaa59c79c046d7480`.
- Timing ISO: `a8f59f8374c5a599b5a1628fdefb37b044c6ceb0643f6ea6fa8319771419166a`.
- Validation ISO: `b9580d34aff04e43e03ef3b20889c96e789e34f829e887fbdedef62c3dc736d9`.
- Matched AE: `gflux-immutable-fork.lsnowfq5`; exploratory unmatched caching:
  `gflux-immutable-fork.9oqcekso`.
- Matched lifetime off: `gflux-exec-image.zctmbv_b`, `.nyu54yjg`, `.dn5qqrul`;
  on: `.05r__3jf`, `.nsdhayc5`, `.oiu3y83z` (same prefix).
- Correctness: `gflux-exec-image.w8nvfbl8`; unregistered libc: `.uyx7ho8v`;
  bash: `.vvqjzuqf`; fork suite: `gflux-fork-rewrite.sjn1wb1b`;
  syscall suite: `gflux-syscall-work.9h6sh481`.
- Feature-disabled control: `gflux-exec-image.cnrm_lr7` and
  `build-immutable-feature-off.log` (functional control, not timed).
- After host library copies/directories became mode 0555, libc and direct bash
  were rechecked on the production image: `gflux-exec-image.c44gn6v5`, both pass.
- `build-flux-glibc-20260929.log`, `build-immutable-final.log`,
  `make-check-immutable-cache-control.log`. Metadata includes exact artifact
  hashes and the unmodified AE source/ELF; harnesses are in `tests/`.

## September 30 follow-up: preserve Flux behavior, admit ordinary fragments

The failed patched-glibc getpid page ends in `48 8d 58`, an incomplete ordinary
LEA. It contains neither a raw syscall nor the Flux sigreturn call gate, and
no MPK-sensitive instruction core. B nevertheless tried to decode every byte
and rejected the final fragment. The same new `libc-page` fixture reproduces
ENOEXEC on the frozen September 29 validation ISO and passes on the new ISO.

The new B prefilter scans **every byte** for syscall or Flux sigreturn-gate
candidates, including candidate prefixes at the end of the range. Candidates
still use the existing strict decoder and patch rules. Without a candidate,
that planner cannot retain any patches (red-zone patches are retained only
in syscall-bearing regions), so B decoding is skipped. This is not executable
admission: MPK candidate analysis, final patched-byte scanning and executable
neighbor checks still run. The Flux gate addresses, sigreturn transformation,
R0 ABI, patched glibc, and export/overlay policies were not changed.

Validation on 5418Y, MPK-on/B:

- Explicit old-ISO failure: `gflux-exec-image.g_0c0u7b` returns ENOEXEC on the
  single-page RX restoration. The same operation now succeeds, including
  child-only modification, original-file DONTNEED/refault and restored execution.
- Boot selftest covers 65,536 short inputs, complete/partial gate candidates,
  ordinary tails and exact Flux sigreturn CALL→JMP patch output. Complete
  filtered short streams are checked against the strict planner too.
- Ordinary cross-page LEA executes with either page publication order;
  eight split WRPKRU/WRGSBASE-core cases remain rejected. No candidate was
  converted into an unconditional success that bypasses MPK checks.
- All 17 fork cases, 17 syscall-work cases, 13 image/policy cases, the B
  instruction-byte/dispatch test, and `make check` pass. The rebuilt image-feature-
  disabled control passes six cases, including single-page libc and bash.
  128 allocation-failure positions: 6 mmap failures, 10 fallbacks, 112 images,
  all followed by successful recovery.
- Real-library corpus: libc, libm, loader, zlib, libstdc++ and libgcc_s pass.
  libcrypto remains rejected at the **same** file offset `0xb672f` as before
  (mixed executable/data content). This unresolved failure is not counted as
  a pass; general candidate-bearing fragments remain conservative too.

Fork performance regression control uses the same rebuilt patched libc, AE
ELF, immutable cache, 2 GHz fixed policies/Turbo off and single Linux CPU as
above. No compilation runs during timing. Six alternating runs, each 2,000
forks, report these means of the original AE per-run means:

| Configuration | Parent fork return (us) |
| --- | ---: |
| Previous frozen ISO, shared images | 41.056 |
| New prefilter ISO, shared images | 41.232 |
| New prefilter ISO, anonymous runtime backing | 55.551 |

The new/old shared-image difference is +0.176 us (~0.4%), within the observed
run-to-run spread; this is not a statistical guarantee or a claimed fork speedup
from the prefilter. The host minimum frequency was found at 800 MHz before
work and restored to 2 GHz before these tests. The benchmark rechecks policies
and Turbo before each run.

Evidence: `/home/oslab/flux-gr3/evidence/mm-20260930/rewrite-compat/`.
Final image tests: `gflux-exec-image.zz8u44g7`; feature-off: `.1k4rw1am`;
fork: `gflux-fork-rewrite.dt2y_z7p`; syscall: `gflux-syscall-work.yva6dl93`;
B dispatch: `gflux-syscall-dispatch.urn_o_6m`; corpus:
`gflux-rewrite-libraries.g6qesfhs`; performance: `gflux-immutable-fork.skl2i48h`.
The harness's optional `--control-image` reproduces the old/new comparison.

- New production ISO SHA-256: `0986bb95400d113b804e04d59ef7cd80ddcae5abe54c63b42da5774635537605`.
- New validation ISO: `b9222b721e9ab0e36ae3f231424c189b3bbee48d5edc880c9e7420d85250ae69`.
- Feature-disabled ISO: `999a2beb2c38ef654b0238151d918c6ab84d376ca2d205d4552f6c7c06cdb742`.

`/proc/maps`/map_files identity integration, arbitrary mutable source coherence,
and the libcrypto mixed-code/data admission gap remain unfinished. The change
does not broaden immutable-source eligibility or turn off MPK validation.

## libcrypto follow-up: mixed data with selective NX/XOL

The libcrypto rejection has two causes, not just a missing instruction:

- At file offset `0xb672f`, bytes `62 4d ab ab e6` in the AES lookup area are
  treated as an instruction by linear decoding and rejected.
- The same RX segment contains `0f ae dc` at `0x1af76d`, matching gFlux's
  conservative WRGSBASE-core rule. There is no WRPKRU core in this segment.
  Its ten `0f 05` candidate occurrences also prevent the no-candidate fast
  path; for example, the one at `0xca545` is inside a CALL displacement.

Skipping errors or modifying table bytes would not be a compatible fix. The
implemented fallback discards **all uncommitted** B/red-zone/MPK patches for
an undecodable range and retains the original bytes/native syscall ABI. A
range with a Flux sigreturn CALL-gate candidate is excluded from this fallback,
so required CALL→JMP adaptation is not silently lost. ENOMEM, inaccessible
neighbors and final patched-stream failures are not treated as decode success.

The complete original byte stream and executable neighbors are scanned with
the existing MPK rules. A bitmap marks pages intersecting a forbidden core;
those pages keep hardware NX and execute only checked instruction snapshots
through the existing XOL path. Data reads see unchanged bytes. Other pages
remain directly executable. Here that is **1 NX/XOL page out of 820**, not
single-stepping the entire library. A raw syscall that really executes uses
the already-supported R0→R3 native delegation path; ordinary valid B inputs
keep their previous rewrites.

Publication uses a task-owned immutable policy rather than a blanket boolean.
Other tasks check transaction ownership before dereferencing it; it is
withdrawn before freeing the bitmap. Image backing retains the per-page
decision for child faults. The follow-up also conservatively refuses to
certify a huge leaf from only its first base-page bit. Normal image mappings
are already base-page-only, and anonymous publication rejects compound pins.
No R0 ABI or patched glibc code changed.

Completed validation on 5418Y with the rebuilt patched Flux runtime:

- All seven real-library corpus entries now pass, including libcrypto's mmap,
  withdrawal, republishing and unmapping.
- Real dlopen/RTLD_NOW plus SHA-256(`abc`), an AES-128 known vector, P-256 and
  P-521 signing/verification, invalid-signature rejection and fork/child SHA
  all pass. Both default CPU capabilities and `OPENSSL_ia32cap=0:0` pass.
- Synthetic mixed RX mappings retain **all original bytes**, run native
  syscalls on both direct and XOL pages, preserve fork/private-write isolation,
  and deliver SIGILL for an attempted WRPKRU. Split WRPKRU/WRGSBASE tests now
  accept either publication rejection or demonstrated execution rejection
  when NX/XOL publication succeeds; they do not equate VM_EXEC with direct X.
- All 17 fork tests, 17 syscall-work tests, 16 image/policy cases, the
  feature-disabled six-case control and `make check` pass.
- Kernel tests check actual NX/XOL PTE bits, page-local/inter-page/external-
  edge bitmap decisions, unchanged sensitive bytes and reusable transaction
  state after both fallback and a real Flux-gate rejection.

**Last recheck is blocked, not counted as passed.** During the final build,
5418Y (`100.100.0.47`) stopped responding to SSH, ICMP and Tailscale ping.
The last huge-leaf defensive guard and an additional full-libcrypto-text
byte-equality assertion have not been confirmed on the final rebuilt image.
The scheduled B-dispatch/performance recheck and local copying of the latest
remote evidence likewise remain unconfirmed. No reboot/module switch was
attempted; the remote build's final state is unknown. No new performance
claim is made from this work. The previously completed functional results
above precede those final additions.

Remote evidence under `/home/tiankaifu/gflux-validation-20260925/run/`:

- `gflux-rewrite-libraries.3ac_qx57` — seven corpus passes.
- `gflux-exec-image.t_up8ltb` — sixteen enabled-feature cases.
- `gflux-exec-image.9z392ooj` — six feature-disabled cases.
- `gflux-fork-rewrite.semvzeii`, `gflux-syscall-work.e2kbc5fh`.
- Earlier focused passes: `gflux-rewrite-libraries.w3wxek_r`,
  `gflux-exec-image.3oc7t4vd`, `gflux-exec-image.nk7t72uu`.

Validated artifacts use `crypto-final-{compact-validation,compact-perf,perf-clean}.iso`;
the interrupted final build targets `crypto-guard-*.iso`. The remote log is
`build-crypto-guard-compact-validation.log`; previous check log is
`make-check-crypto-final.log`. The new fixture is `tests/apps/crypto-compat.c`
(build on 5418Y with OpenSSL development headers, `cc -O2 -Wall -Wextra -Werror
tests/apps/crypto-compat.c -ldl -o ROOT/bin/crypto-compat`). The runner adds
`--case crypto`, `--case crypto-soft` and `--case mixed`. Place the unmodified
library at `ROOT/corpus/libcrypto.so.3`; the runtime remains `/gflux-runtime`.
The tested library SHA-256 is
`6a66c3ba6b3749aacc9497973fff00f6ba61c703ba7015d0d7ab3fd9510974b6`.

This is not a claim that every crypto provider/algorithm or every instruction
supported by x86 is supported by XOL. Source-file identity integration and
mutable-source snapshot coherence remain separate unfinished work.
