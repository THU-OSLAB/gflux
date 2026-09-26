# Application SYSCALL: R0 delegation versus zpoline

2026-09-26. `Application SYSCALL dispatch` is a mutually exclusive Kconfig
choice. Default remains B; no R0 ABI, host-kernel, Flux module or virtual CPU
capacity change is required.

- **A: `CONFIG_GFLUX_NATIVE_SYSCALLS=y`** keeps native SYSCALL and red-zone
  bytes. Existing R0 raw-SYSCALL exception delivery reaches R3's
  `gflux_direct_syscall()` and Linux syscall-work machinery. Tagged private
  R0 operations still require R3 authority; App MM_CREATE is rejected with
  EPERM. The existing custom-libc direct-CALL ABI is not converted by this
  choice: use the original host loader/libc for native-instruction A/B.
- **B: `CONFIG_GFLUX_ZPOLINE_SYSCALLS=y`** retains syscall/red-zone rewriting
  and R3 call gates. Native delegation remains available as a fallback.

## MPK admission is separate

Both modes retain private execution snapshots, write exclusion, protection-key
transitions, TLB completion, and validation of the final bytes plus executable
neighbors. New JIT code, writes followed by executable publication and changed
backing cannot inherit stale admission merely because initial exec passed.

A scans the entire newly admitted executable range for sensitive byte patterns.
If none are present, instruction decoding and patch generation are unnecessary.
If any are present, the existing MPK decoder/patch policy still processes the
range. This is not yet decoding only the few instructions around a match.
B still analyzes syscall/red-zone boundaries as well as MPK-sensitive bytes.

The shared fixed three-byte scanner now shifts bytes directly instead of
calling out-of-line memmove for every byte. A remote compiled test exhausts
all 16,777,216 triples, verifies the same nine forbidden patterns and checks
split-fragment window state. These patterns cover WRPKRU and WRGSBASE;
XRSTOR cannot restore PKRU because the existing R0 XCR0[9]-clear invariant
is retained and checked by image admission.

Only executable mappings are scanned: the application, ELF interpreter,
shared-library executable segments and newly published JIT code. Not all
process memory is rewritten, and not every scanned byte is modified. However,
the existing FOLL_WRITE snapshot preparation still privately COWs the whole
target range. A does not by itself eliminate anonymous fork PTE copying.

## Controlled A/B

ne5260m7-5418y, 2 GHz min=max, Turbo off, MPK-on, compact code enabled equally
in A/B. SMP kernel with one Linux worker (host CPU3) and mandatory sidecar
(CPU2); backend CPU0, 1 GiB. All compilation was remote, up to 16 jobs, and
completed before timing. MM/PTE probes, boot selftests, path-stat observations
and immutable execution-image conversion were disabled in timing images.

Three alternating blocks, two runs per variant per block. Same benchmark
ELFs and original host loader/libc. Numbers below are medians of six per-run
medians, not pooled percentiles:

| Measurement | A: R0 delegation | B: zpoline |
| --- | ---: | ---: |
| getpid, 1024 samples/run | 1806 TSC ticks | 649 TSC ticks |
| getpid per-run p95 | 1876 ticks | 652 ticks |
| Parent fork return, 128 forks/run | 51.694 us | 51.916 us |
| Parent fork-return p95 | 83.735 us | 86.330 us |
| Prepare 2-MiB synthetic executable mapping | 5.622 ms | 201.656 ms |
| Fork with that extra mapping, 64 forks/run | 74.984 us | 75.899 us |
| Fork/one-page child work/exit/wait with extra mapping | 213.128 us | 212.613 us |

The empty timestamp-pair median is 76 ticks, included in getpid samples, not
subtracted. Getpid is a lightweight Linux syscall, not an empty R0 service.
Native-Linux controls paired with the ordinary fork benchmark have median
27.376 us. The extra-mapping workload is distinct and must not be mixed into
the ordinary-fork comparison.

The mapping fixture consists of 512 getpid/return functions with NOP padding,
one per base page; it deliberately stresses decoding. Its setup interval is
mmap plus snapshot/admission/publication, **not total ELF exec/startup time**.
A is about 35.9x faster there, but this does not establish the same speedup
for real programs/libraries containing different instruction densities or
sensitive byte patterns. A getpid costs about 1157 extra ticks (0.579 us at
2 GHz); ordinary fork improves only ~0.4%, not a meaningful demonstrated
fork speedup. The retained anonymous backing is still the structural issue.

## Validation and evidence

Both A and B pass all 16 fork/rewrite/UFFD/protection cases and 17 syscall-work cases,
including ptrace, seccomp argument checks, syscall restarts and SYSEMU. The
new dispatch fixture checks actual file and anonymous/JIT syscall bytes,
getpid results, App rejection from the R0 private namespace (A), and SIGILL
after writing and re-admitting a WRPKRU payload. All six clean runs in each
mode pass these checks. Remote make check passes, including exhaustive byte
scanner coverage. This is Intel MPK-on SMP validation, not physical AMD or
all MPK-off/UP combinations.

The initial A validation stopped at a selftest that required an overlong but
MPK-safe instruction stream to fail admission. It now uses an overlong stream
containing WRPKRU, preserving the rejection/transaction-cleanup test in both
modes. A byte-safe malformed instruction need not be decoded by admission;
executing it retains the hardware's fault behavior. An early diagnostic
fixture accidentally embedded WRPKRU in a compiler-generated immediate in
its own text; it now constructs the forbidden test from volatile data. Failed
runs were retained and excluded from the separately identified timing series.

Local evidence: `/home/oslab/flux-gr3/evidence/mm-20260925/ne5260/syscall-ab/`.
`syscall-ab.log` identifies the twelve dispatch/mapping result directories and
ordinary-fork directory `syscall-ab.aTkGSIZX`. Runner is in the outer
`evidence/mm-20260925/run-syscall-ab.sh`. Exact dispatch/mapping fixture ELFs
and sources are archived in their result directories.

- A timing ISO: `113ca836b769d9e93a4b4ead73cf00508c01123d2c848a9f4ea4521501fafb3d`.
- B timing ISO: `e35bb0c5c5f3a0e10442558444754f8073d34f29ee05c957adff395f09c255c5`.
- Dispatch fixture: `850b409871d1360c1b8cd55d0410c3e3ebbc8c32adc596748b8d914e1ffc424d`.
- A functional suites: `gflux-fork-rewrite.nts4x550`, `gflux-syscall-work.oclofn08`.
- B functional suites: `gflux-fork-rewrite.r1y6_hyl`, `gflux-syscall-work.ryb6jcgb`.
