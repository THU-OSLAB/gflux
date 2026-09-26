# B/zpoline: patch density, anonymous backing and redundant decoding

2026-09-26. B remains the default. At the user's direction the execution-image
prototype remains limited to sealed files; ordinary ELF backing, file identity,
private-write semantics and R0 protocols are unchanged.

## Why a small rewrite creates large fork work

The RX admission transaction first temporarily grants RW/NX and calls
`gflux_rewrite_pin()` with FOLL_WRITE across the **whole range**, before the
patch plan exists. Each file page becomes a private anonymous base page;
admission explicitly requires PageAnon, PageAnonExclusive and controlled
references. This stabilizes bytes against other writable aliases during MPK
validation, but it is not a requirement that zpoline modify every page.

Fork usually shares the code's physical pages through COW, not another byte
copy of the full image. The cost is that Linux's `vma_needs_copy()` sees
anon_vma and cannot skip page-table copying. It traverses PTEs and maintains
page references/rmaps, plus gFlux inherited-admission checks. Merely reducing
patch bytes is insufficient: even selectively COWing a few pages leaves the
containing VMA with anon_vma, so the file-refault shortcut remains unavailable
for that VMA. Clearing anon_vma or skipping copies would not be a valid fix.

The diagnostic maps each real ELF PF_X/PT_LOAD segment independently, then
compares its admitted bytes with pread of the original file and reads smaps.
This is an admission test, not execution of the relocated library. Identical
patch density and anonymous sizes were observed in both versions and all
three runs per version:

| Library | Scanned pages | Changed pages | Changed bytes | Anonymous backing |
| --- | ---: | ---: | ---: | ---: |
| libc.so.6 | 393 | 63 | 1139 | 1572 KiB |
| ld-linux-x86-64.so.2 | 43 | 16 | 112 | 172 KiB |
| libm.so.6 | 127 | 0 | 0 | 508 KiB |
| libstdc++.so.6 | 348 | 0 | 0 | 1392 KiB |
| libgcc_s.so.1 | 36 | 0 | 0 | 144 KiB |
| libz.so.1 | 18 | 0 | 0 | 72 KiB |

These are whole-range snapshot costs even when **no instruction changed**.
MPK still needs byte stability; skipping FOLL_WRITE without replacing that
ownership/lifetime guarantee would expose a validation-to-execution race.

## This iteration's bounded optimization

B still decodes syscall/red-zone boundaries and validates the final patched
stream and executable neighbors. It now prefilters original bytes before
the separate MPK decoder pass. Without a sensitive pattern, that second
instruction decode has no work and is omitted. With a pattern, the old MPK
decoder/patch policy runs unchanged. A uses the same prefilter as before.

Tests cover dangerous original bytes, instruction/page boundaries, and a
safe original stream whose proposed patch introduces WRPKRU: the final
overlay scan still rejects the latter. The exhaustive 24-bit scanner test
remains enabled. No new ISA, unchecked PTE publication or weaker MPK rule.

## Measurements

ne5260m7-5418y, 2 GHz min=max, Turbo off, MPK-on, compact code in both images,
sidecar CPU2 and one Linux worker CPU3, backend CPU0, 1 GiB. All builds remote,
16 jobs maximum, no compilation during timing. Timing images disable all
MM/PTE probes, boot selftests, path-stat observation and execution-image
conversion. Three alternating blocks; one complete seven-library corpus per
variant/block. The original host loader/libc is used in measurement mode.

`--measure` preads original bytes before timing, so file contents are warmed.
Timing covers mmap and its snapshot/admission/publication, not ELF process
startup. Comparing bytes and reading smaps happens **after** timing. Medians
of three per-mapping observations, milliseconds:

| Executable segment | Before | Prefilter |
| --- | ---: | ---: |
| libc | 70.253 | 71.541 |
| loader | 7.657 | 5.226 |
| libm | 19.289 | 11.266 |
| libstdc++ | 57.058 | 33.575 |
| libgcc_s | 9.562 | 4.514 |
| libz | 3.237 | 1.839 |

Libc has MPK-sensitive bytes and still takes the second decode; the added
prefilter has a cost. Its observed +1.8% is not a speedup and is not hidden.
Sharing decoded instruction results between the two analyses is a further
candidate; it must preserve provisional red-zone removal and patch-overlap
rules. It has not been implemented in this iteration.

A separate NOP-heavy 2-MiB mapping, six runs/384 forks per variant, gives
median mmap preparation **200.706 -> 110.164 ms** (~45% lower). With that extra
mapping, parent fork-return median is **75.558 -> 75.889 us**; complete
fork/one-page child work/exit/wait is **211.848 -> 210.567 us**. These small
fork differences do not establish a speedup: anonymous backing is unchanged.
This synthetic workload is not ordinary fork or total application exec time.

## Validation and outstanding compatibility issue

- Remote make check passes, including 16,777,216 byte triples and the ABI/PTE
  checks. Kernel selftests exercise the new prefilter and final-overlay guard.
- All 16 fork/rewrite/UFFD/protection tests and all 17 syscall-work tests pass.
- Dispatch fixture confirms B file/JIT opcode rewriting, syscall results,
  restoration, and denial after writing/re-admitting a WRPKRU payload.
- Six real libraries pass; **libcrypto.so.3 still fails**, unchanged in every
  before/after corpus run. It is retained as a failing compatibility result,
  not omitted or relabeled a successful full corpus.

No ordinary-ELF shared backing extension was made. The sealed-only snapshot
prototype and its documented constraints remain as previously implemented.

## Evidence

Local: `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/b-prefilter/`.
`b-prefilter-ab.log` lists six corpus directories and six synthetic benchmark
directories. `b-prefilter-ab.6Ar7uHbe` retains per-run corpus summaries; exact
fixture ELFs/sources and corpus hashes are archived in each corpus directory.
Runner: outer `evidence/mm-20260925/run-b-prefilter-ab.sh`.

- Before ISO: `e35bb0c5c5f3a0e10442558444754f8073d34f29ee05c957adff395f09c255c5`.
- Prefilter ISO: `e39f0b997055c2b698ca564bdac35bdf534a6fabcfbabcd1cdeb7cdce696799e`.
- Validation ISO: `995e370ce804d88969432a1bdbf82a2c91025bcea30dfb307b69bee03b255c34`.
- Corpus fixture: `d5519df834bbfe7cbb667bd4d59e6ea22af78ccb1ae35fde81193574cf4512ec`.

Functional suites: `gflux-fork-rewrite.k638rmhy`,
`gflux-syscall-work._15roqvl`, `gflux-syscall-dispatch.7ldbljdw`.
An initial orchestration attempt could not read root-owned result directories;
it stopped after one baseline corpus. The reader was corrected to use sudo;
that preliminary run is not part of the controlled series above.
