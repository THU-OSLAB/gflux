# schbench RPS: matched executable and layout controls

Date: 2026-09-25. Base checkout: `1c596fc16`, plus the FMA4 compatibility
change and the opt-in external-ELF test driver in this working tree.
All builds and runs took place on 5418. No Flux module, 225H run, host clock,
mitigation or KVM-global setting change. No concurrent compilation during
timed measurements. MPK stays enabled in the guest.

## Result: the large throughput gap was not a measured kernel cost

The earlier roughly 2800 RPS guest used a statically relinked benchmark with
the PID1 wrapper linked into its image, while the roughly 4280 RPS native
control used a normal dynamic ELF. That changed application code placement.
Those results remain historical measurements, but are not an isolated
estimate of gFlux's kernel throughput overhead.

After fixing FMA4 decoding, gFlux executes **the same unmodified dynamic ELF**
and the same libc, libm and loader files as the native control. No alignment
option is added to this primary comparison. Three alternating pairs give:

| Metric (median of three per-run summaries) | Native Linux | gFlux |
| --- | ---: | ---: |
| Average requests/s | 4279.82 | 4297.28 |
| Request p50, us | 3346.432 | 3362.816 |
| Wake p50, us | 5.415 | 4.059 |
| Wake p99, us | 16.111 | 7.223 |
| Wake p99.9, us | 18.848 | 13.935 |

Per-run RPS: native 4278.63 / 4283.82 / 4279.82; guest
4301.73 / 4297.28 / 4295.80. The approximately +0.4% guest RPS difference is
not a claim of superior CPU efficiency: both have 16 physical workload cores,
but gFlux additionally dedicates a sidecar and QEMU backend cores. Host and
guest kernels also differ. What this experiment rules out is attributing the
earlier approximately one-third RPS deficit to gFlux's IPI/scheduler path.

Workload remains AE `-m 1 -t 15 -r 30 -C`, default matrix size/work count and
100-us sleep. Physical message CPU4, worker mask CPUs5-19; guest logical
message CPU0, worker mask CPUs1-15. Sidecar CPU20, QEMU backend CPUs0-3. The
17-vCPU extension is confined to the previously authorized experimental copy.

ELF SHA256: `fe3b79cc059778364e67c82c4b04a10c41f75c541e6f87c79c6d0f5d4b612da4`.
Byte equality with native was checked for the executable and all three shared
runtime files. The new `SCHBENCH_EXEC_PATH` driver forks/execs the ELF without
relinking it; its setup/counter collection stays outside schbench's timed loop.

## Causal control: same instructions, different placement

The extracted `do_some_math` body is 203 bytes, identical in the former guest,
native dynamic and native static binaries (SHA256
`f533268e9f5142139037256753a55652cb78b78f15450e2047b0c11c1651fc68`). It has no
RIP-relative data references or external calls. The native diagnostic copies
those exact bytes to an RX page at a selected cacheline offset. Matrix data,
dimensions (104), rounds and output checksum are unchanged.

Single-core native PMU control, 1000 matrices per process, CPU4:

| Function offset mod 64 | ns / matrix | User IPC | IDQ uops not delivered |
| --- | ---: | ---: | ---: |
| 0 | 690304 | 6.60 | 17,511,130 |
| 16 | 690714 | 6.59 | 39,582,817 |
| 32 | 1138990 | 4.00 | 5,759,033,347 |
| 48 | 904023 | 5.03 | 2,783,360,999 |

Retired instructions remain approximately 9.244 billion and every output
checksum is 71963722. PMU events ran without multiplexing. This demonstrates
a large placement-sensitive frontend delivery effect without any guest,
IPI or Linux-R3 transition. It does not identify a unique hardware erratum:
the slow case does not show a compensating MITE-uop increase, so do not label
it the old JCC microcode workaround merely because a boundary is crossed.

The hot loop starts at function offset 0x88 and ends at 0xa1. For function
offsets 32/48 it straddles a 64-byte boundary; for 0/16 it does not. Native
dynamic math starts at relative 0x4140; the old guest static function is at
0x402130; native static is at 0x403720.

A separate whole-program control uses identical static ELF files in native
and guest, with and without `-falign-functions=64`. This is diagnostic, not
the canonical benchmark or a kernel optimization. The math body stays byte
identical; the aligned static function is at 0x403740.

| Static executable | Native RPS | Guest RPS |
| --- | ---: | ---: |
| Original layout | 2559.92 | 2561.96 |
| 64-byte function alignment | 4282.92 | 4294.16 |

Again, cells are medians of three alternating runs. Both systems show the
same large layout sensitivity. The primary dynamic-ELF comparison above
does not need this compiler flag or a replacement math implementation.

## FMA4 compatibility fix

The first dynamic-ELF run failed while admitting system libm: bytes
`c4 e3 f9 6b c2 10` at file offset 0x32804. The upstream Linux 6.6 instruction
attribute tables lack FMA4. A gFlux-only adapter supplies the twenty missing
map-3 / 66 opcodes and preserves upstream ModRM/SIB/displacement/immediate
decoding; the rewriter additionally validates their VEX form. No arbitrary
decode-error skipping, MPK disable, or generic Linux opcode-table mutation.
See `rewrite-flux-audit.md` for scope and the compatibility comparison.

## Kernel layout inspection: separate issue, not mixed into these results

The image starts at virtual 0x700004000000 / physical 0x04000000. The fixed
0x700000000000 alias preserves low address bits and page/cacheline offsets.
The linker retains Linux TEXT_TEXT (hot/unlikely ordering), SCHED_TEXT,
LOCK_TEXT, IRQENTRY_TEXT, page-aligned, cacheline-aligned and read-mostly
data macros; L1_CACHE_BYTES is 64.

There is a real declaration gap: x86 selects FUNCTION_ALIGNMENT_16B while
gFlux's CONFIG_FUNCTION_ALIGNMENT is zero. Actual GCC -O2 still defaults to
16-byte function alignment; sampled `try_to_wake_up`, `__schedule` and
`schedule` addresses are aligned. Some section-boundary markers are not.
Thus zero does not prove all compiled kernel functions are unaligned.

The kernel's large-PIC code model also follows the current distance between
its high user address and zero-based per-CPU offsets. Changing the image base
or code model would be a separate ABI/layout experiment. Neither that change
nor a kernel alignment change was made in these RPS comparisons. Restoring
the x86 alignment declaration should be measured separately rather than
credited with the application-layout throughput recovery.

## Evidence

Remote: `/tmp/gflux-rps.NGiY51Ly` on 5418. Local logs/source diagnostics:
`/home/oslab/flux-gr3/evidence/rps-20260925/`.

- `math-layout.log`, `pmu-{0,16,32,48}.csv`: native identical-byte control.
- `{native,guest}-{slow,fast}-{1,2,3}.log`: static layout factorial control.
- `dynamic-{native,guest}-{1,2,3}.log`: primary unchanged dynamic ELF comparison.
- `dynamic-first.log`: original decoder rejection, not a successful run.
- `fma4-regression.log`: MPK-on decode/security/runtime regressions.
- `dynamic-fma4.iso`, `static.iso`, `static64.iso`: frozen experiment images.

The AE reference checkout was only read. There is no newly measured Flux-kmod
comparison in this round; historical Flux numbers must remain labelled as such.

Final validation: MPK-on SMP, MPK-off SMP and UP regressions passed, including
the new FMA4 decoder cases. `make check` passed. The standard MPK-on image
was restored and the local compilation database refreshed from its completed
remote build. Validation was completed before committing this round.
