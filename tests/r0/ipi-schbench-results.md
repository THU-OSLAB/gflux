# IPI paths and 16-worker schbench, 2026-09-24/25

## Final round summary

This is a chronological experiment journal: earlier tables are not the final
working-tree result. Optimization for this round is closed at the user's
request; no further performance changes are pending in this round.

- Latest matched cache-local policy A/B (three alternating pairs): wake p50
  4.043 -> 3.844 us (-4.9%), p99 8.120 -> 7.463 us (-8.1%), average RPS
  2871.88 -> 2883.34 (+0.4%). Extreme-tail gains are not uniform.
- Current production cross-core R3 kernel-thread IPI send-to-resume median:
  5710 invariant TSC ticks. Earlier minimal R0-only probe: 3686 ticks.
  These are different experiments, not subtractable stage measurements or a
  demonstrated hardware lower bound.
- Removed avoidable kernel-root CR3 flushes, redundant lazy-mm switches and
  synchronous success logging; added CPUID-derived LLC scheduling topology.
  The same-LLC wake policy is now explicitly approved and integrated through
  a separately maintained generic patch; no R0 ABI change.
- APICv/IPIv were already enabled. Separate traces found no worker ICR/EOI
  interception, not zero exits across the whole VM. No missing hardware knob
  has been demonstrated.
- The latest pre-hook same-host native comparison had wake p50/p99
  5.383/16.927 us and RPS 4279.30. Native and guest differ in kernel, libc,
  linking and sidecar resource usage; this is a system comparison, not a
  matched-binary comparison. The remaining guest throughput gap cannot be
  assigned solely to IPI (see the application-layout controls).
- Historical Flux p50/p99 2.844/3.987 us remains an unmatched historical
  reference, not a freshly reproduced same-host result. No Flux kmod loaded.
- Integrated `make check`, policy/default-code equivalence tests, and MPK-on,
  MPK-off and UP runtime regressions passed on 5418. Local compilation
  database refreshed; no local compilation. Changes remain uncommitted.

See the final section for fresh image hashes, per-run values and evidence.

## Scope and provenance

All builds and executions were on oslab-xeon-5418, reached through the configured
i9 SSH jump. No Flux module was loaded; no host frequency, mitigation or KVM
parameter was changed. The production source baseline is f2f2e229f.

The user authorized an isolated 17-vCPU experiment, not a production capacity
change. The experiment is /tmp/gflux-schbench.MgRrcg4B on 5418:

- one R0 sidecar on physical CPU20;
- 16 Linux CPUs on physical CPUs4-19, message thread on CPU4, workers on CPUs5-19;
- QEMU's non-vCPU threads inherit CPUs0-3;
- all workload cores are distinct physical cores on socket/node 0.

The copied AE schbench source SHA256 is
`8ea7f5e03b3b631e483e9ba124519b576081f96bfed9bc31ae6db3cbfd448f13`.
AE checkout: 4d7a5a7e28b570356286b4601665f44618ef766d; Flux checkout:
8ffa052e4a2cd43070078d98e49169432714ef35. The guest links the installed fixed
Flux libc from source revision 4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8.
The benchmark itself was rebuilt on 5418; the reference repository was not edited.

The original script `scripts/schbench/run_flux.sh` runs make clean, replaces the
reference configuration, loads Flux kmod and later unloads it. It was inspected,
not executed. Native/gFlux runs use independent source/output directories.

## 16-core wakeup results

Canonical AE arguments: `-m 1 -t 15 -r 30 -C -M 0 -W 1-15`.
Native uses equivalent physical affinity `-M 4 -W 5-19`, with taskset 4-19.
Guest PID1 is the small schbench-init.c wrapper around the unmodified benchmark
translation unit (main renamed at compilation). It verifies 16 available Linux
CPUs and prints completion status. Guest MPK is on.

Three alternating native/gFlux pairs, no concurrent build. Each cell below is
the median of three per-run values, not a pooled-sample percentile.

| System | Wake p50, us | Wake p99, us | Wake p99.9, us | Request p50, us | RPS |
| --- | ---: | ---: | ---: | ---: | ---: |
| Native Linux, rebuilt dynamic benchmark | 5.463 | 19.040 | 22.816 | 3346.432 | 4269.29 |
| gFlux, static fixed-libc benchmark | 5.223 | 10.255 | 22.816 | 5283.840 | 2780.06 |
| Historical Flux AE log, not rerun | 2.844 | 3.987 | 8.944 | 3338.240 | 4333.90 |

Formal runs: native-{1,2,3}.log and ready-{1,2,3}.log. Guest wake maxima:
2480.919 / 1218.363 / 1230.953 us; native maxima:
3358.523 / 3135.452 / 3112.190 us. Outliers were not removed.

The historical Flux log is dated July 14, uses a 6.6.144-flux host kernel and
records worker host CPUs25-40, whereas this host currently runs 6.8.0-139 and
has 24 online physical cores. Its command line also lacks the explicit affinity
options of the current script. It is a reference point, not a matched A/B or
proof of a precise Flux/gFlux ratio.

The selected current gFlux configuration is PREEMPT/HZ=1000, MPK-on, NR_CPUS=16.
An attempted NoPreempt/HZ=100 control is excluded for the stale-ELF issue below.
No conclusion about a configuration effect is drawn, and no production kernel
configuration was changed.

## Throughput is sensitive to the benchmark's layout

The AE README names Wakeup Latencies, not RPS, as the primary metric. In -C mode,
Request Latencies measures the matrix work and excludes its preceding usleep.

Two single-run diagnostic controls:

| Control | Wake p50 / p99, us | Request p50, us | RPS |
| --- | --- | ---: | ---: |
| Native benchmark linked statically with host libc | 4.019 / 9.456 | 5693.440 | 2554.09 |
| Guest benchmark rebuilt with -falign-functions=32 | 5.176 / 10.607 | 3371.008 | 4273.41 |

The second changes benchmark function alignment, not a kernel fast path or host
setting. It restores approximately native throughput without materially reducing
the wakeup metric. Native/guest do_some_math object disassemblies otherwise show
the same arithmetic instruction sequence. This is strong evidence of build/layout
sensitivity; it does not identify a particular frontend/cache mechanism.
These are diagnostic controls, not replacements for the canonical three-run rows.
The original 35% RPS deficit must not be attributed to IPI overhead.

## Which paths actually execute during schbench?

A separate fresh diagnostic image mounts procfs and takes per-CPU R0 counter
snapshots outside the timed benchmark. It collected 87,286 wake samples and:

| R0 counter delta | Count |
| --- | ---: |
| All R0 syscalls | 522,276 |
| MM switches | 519,722 |
| CR3 flushing activations | 259,976 |
| PCID-retaining activations | 259,746 |
| R3 notification-send syscalls | 1,005 |
| Hardware notification entries, including timers | 567,464 |
| Notification poll gates | 2,366 |
| Explicit full-context resumes | 1,212 |
| Page faults | 1,210 |
| Timer registration/syscalls during interval | 0 |
| Old notification-return gates | 0 |

These are sequential per-CPU snapshots, not an instantaneous global snapshot.
Observer migration, reporting and benchmark setup are included; counts are not
latency attribution. The diagnostic has R0 ipi-path-probe enabled and is not a
headline timing run.

Only about 1.15 notification-send calls occur per 100 wake samples. Current idle
uses cpu_idle_poll, and Linux set_nr_if_polling can wake an idle CPU without an
IPI; some futex exchanges may also complete without sleeping. Therefore these
schbench wakeups cannot be equated with 87,286 delivered IPIs.

The largest R0 call class is MM switching, not notification sending.
`enter_lazy_tlb()` currently calls gflux_aspace_switch(NULL).
`tlb::activate_root()` treats handle==0 as an unconditional PCID0 flushing load,
even when PCID is available. These are concrete code paths to profile/optimize:

- safely retain/cache the native kernel root's PCID across switches, with full
  invalidation coverage;
- then consider borrowed-mm retention across idle, preserving root capability
  lifetime, destruction/fork fences and committed-return root validation.

The counts alone do not prove how many microseconds either optimization saves.

## Fresh production IPI and low-level breakdown

After detecting stale ELF output, a new production R3 image was explicitly
derived from the current vmlinux. The production R0 build is unmodified.
Three 1024-sample boots, 64 warmups, physical CPU4 to CPU5, MPK-on:

| Production R3 kernel-thread IPI stage | Median cycles |
| --- | ---: |
| send call | 1458 |
| send to Linux callback | 5312 |
| callback to interrupted receiver resuming | 452 |
| send to receiver resuming | 5766 |
| sender observes completion | 6166 |

Per-boot end-to-end medians: 5766 / 5906 / 5756; p95:
5850 / 5998 / 5838. Maximum: 2,242,924 cycles. The large tail remains unresolved;
it must not be called hardware propagation without a correlated trace.
This measures a kernel-thread receiver, not an application-domain IRQ return.

A separate R0-only direct CPL3 probe isolates lower layers:

| Stage | Median of three run medians, cycles |
| --- | ---: |
| Empty rejected notification syscall | 370 |
| Successful sender syscall returning | 1274 |
| Send to receiver's R0 C handler start | 3242 |
| Paired sender-return to receiver C start | 1958 |
| Receiver C start to C end | 936 |
| C end to minimal CPL3 dispatch | 312 |
| Send to minimal CPL3 dispatch | 4482 |

The probe retains its bootstrap return-slot protocol; it is not the production
Linux handler. The 312-cycle interval includes register restore, SWAPGS, IRETQ
and the probe prologue, not IRETQ alone. Do not add independent medians or label
the paired residual as pure hardware time.

An additional experiment stamps immediately after GPR saves and SWAPGS, before
the common C dispatcher. Early-entry to the original C timestamp is about
100 cycles, including the new instrumentation. The earlier stamp remains after
the hardware privilege/stack transition. This rules out thousands of cycles
hidden in that common C prefix, but is not a bare ring0-to-ring0 APIC baseline.

Physical receiver placement controls, sender fixed on CPU4:

| Receiver CPU | Sender return | Send to R0 C | Paired residual |
| --- | ---: | ---: | ---: |
| 5 | 1274 | 3242 | 1958 |
| 6 | 1246 | 3200 | 1956 |
| 12 | 1252 | 3214 | 1958 |
| 19 | 1272 | 3246 | 1972 |

Each uses three boots. These same-socket placements do not reveal a large
placement-related improvement.

## Hardware configuration and comparison boundaries

Observed settings: APICv=Y, IPIv=Y, EPT=Y, VPID=Y; guest PCID/INVPCID available.
Core governor is performance; no_turbo=1 and worker maximum/current frequency
is approximately 2.0 GHz. Read-only MSR snapshots give uncore ratio limit
0x0816 and status low bits 0x16: 0.8-2.2 GHz limits, 2.2 GHz at observation.
The decoding follows the Linux uncore driver for Sapphire Rapids:
[driver source](https://raw.githubusercontent.com/torvalds/linux/v6.8/drivers/platform/x86/intel/uncore-frequency/uncore-frequency.c).
This is a snapshot, not proof that frequency never changes during a run.

The full direct-probe KVM trace contains zero intercepted x2APIC ICR (0x830)
MSR accesses and no nonzero APICv inhibition state. It does contain other exits,
including external interrupts, startup I/O and 24 PAUSE_INSTRUCTION exits.
Their existence over the whole boot/idle trace does not attribute them to an
individual latency sample. No claim of a completely exit-free VM is made.
KVM's APICv/IPIv controls and x2APIC intercept handling are documented in
[the matching kernel-generation implementation](https://raw.githubusercontent.com/torvalds/linux/v6.8/arch/x86/kvm/vmx/vmx.c).

[Shinjuku Table 1](https://www.usenix.org/system/files/nsdi19-kaffes.pdf) reports
1993 average cycles for IPI No Exits (sender 298, receiver 1212; the phases
overlap). It runs its runtime in guest ring0 and maps the real APIC and posted
interrupt descriptors through Dune. It does not have gFlux's R3 sender syscall,
R0-to-R3 delegation and Linux IRQ path. Its older CPU and average metric also
prevent treating 1993 as a directly matched target measurement.
SBB's separate 1878-cycle comparison is not the same original sample set.

There is no evidence here of a missing APIC acceleration switch. Turbo or an
uncore floor clamp would require an authorized same-host A/B; they are not a
demonstrated remedy. No global host tuning was performed.

## Code-level next experiments, not implemented optimizations

1. For schbench: instrument wake enqueue -> target scheduling -> MM switch ->
   userspace resume, then test kernel-root PCID retention/lazy-mm ownership.
2. For actual IPIs: test encoding software causes in dedicated hardware vectors
   so the receiver, not the sender, owns pending publication. This could remove
   a remote locked OR/cache-line transfer. Receiver-local pending is still
   required for software masking and return windows. Vector allocation,
   coalescing, ordering, nesting and lease handoff must be verified.
3. Validate/cache permanent landing-buffer backing at registration instead of
   walking translations on every notification; preserve mapping lifetime and
   authorization, rather than just deleting checks.
4. Profile FPU save/restore and the generic dummy IRQ-descriptor path. Skip
   neither blindly: callbacks and interrupted kernel crypto can use SIMD.

None of these has a measured speedup in this report.

## Artifact integrity issue and excluded runs

The default gflux.elf rule uses if_changed with vmlinux as its prerequisite.
Linux marks vmlinux PHONY; Kbuild's newer-prereqs filters PHONY targets. With an
unchanged objcopy command, a newly linked vmlinux can therefore leave gflux.elf
stale. The experiment observed a Sep 24 23:22 vmlinux alongside a 22:42 ELF.

Formal ready-{1,2,3} runs use the first fresh build and remain valid. The
attempted aligned-{1,2,3} configuration control and diagnostic.log did not
contain their intended R3 changes and are excluded from change attribution.
diagnostic-fresh.log, alignfn.log and the fresh production IPI boots explicitly
use objcopy --strip-debug on the intended vmlinux and retain separate hashes.
The mainline build-rule fix was requested separately, not silently applied.

Initial 17-vCPU startup failures are also retained/excluded. The isolated
capacity patch had to update Rust/UAPI limits, linker per-CPU allocation and
bootstrap delegated PT count. Release artifacts were explicitly rebuilt after
the linker change. Production capacity remains unchanged.

## Reproduction and evidence

Raw data on 5418: `/tmp/gflux-schbench.MgRrcg4B/evidence/`.
Local raw-log/trace copy:
`/home/oslab/flux-gr3/evidence/ipi-schbench-20260925.iqVqN7WW/`.
Production IPI: gflux-r3-ipi.bqGoMcbh; direct probe: gflux-direct-ipi.Rd01UtWw;
early stamp: gflux-direct-ipi.xhfObkGC. The full direct trace is direct-trace.data.

Native command:
```sh
taskset -c 4-19 bench/schbench -m 1 -t 15 -r 30 -C -M 4 -W 5-19
```

Guest command (PID1 supplies the canonical logical-CPU arguments):
```sh
sudo taskset -c 0-3 timeout --foreground 45s gflux-env run-r0 \
  --name schbench --image current-ready.iso --cpus 17 --memory 2G --accel kvm \
  --host-cpus 20,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19
```

## Follow-up: kernel-root PCID retention, September 25

Implemented worker-local retention of PCID 0 for the permanent kernel root.
The key includes owner and root; initial bind, kernel-root adoption, owner
change and shared mapping fences require a flushing bind. Private roots still
use tags 1..8. Shared-map invalidation reaches all online CPUs and clears both
the private-tag cache and kernel-tag eligibility. No mm lifetime, active-root
reference, Linux lazy-mm policy or host configuration was changed.

The ELF refresh bug above is now fixed, with a regression that fails against
the old rule and passes against the actual corrected architecture rule.
Cargo also tracks linker.ld. A separate **invalid** initial PCID A/B used an
old R0 binary after timestamp-preserving rsync: both extracted R0 files had
SHA256 `01d21fad145fb6a2899e5dd36ceb7460a87138a46cb326cba4a5f666956f53c6`.
Those six logs in `evidence/kernel-pcid/{baseline,retain}-{1,2,3}.log` are not
optimization evidence. A forced package rebuild corrected the candidate.

The new `tests/bench-schbench-ab.sh` extracts both R0/R3 ELFs from the actual
ISOs, requires **identical R3 and different R0**, records their hashes, and runs
three matched 30-second pairs in AB / BA / AB order. CPUs/configuration are
unchanged; no compilation ran concurrently. Both variants use the same R3
diagnostic wrapper, with no R0 performance feature enabled. The 17-vCPU
capacity changes remain confined to the isolated experiment copy.

Valid data: `evidence/gflux-schbench-ab.J0GAwj7H/` on 5418, also copied under
the local evidence directory above. Frozen R3 SHA256:
`ce68818332e2bc5b5be5a135e7a20c4ca60a85ffcde9e59456a6c06d284b4cef`.
Candidate R0 SHA256:
`c9ef27bc8a0ddfd970cdde9620fa24738abf181b35cc9d96d0323e1d6a8fd724`.

| Metric | Baseline (median of 3 runs) | Retain kernel PCID | Change |
| --- | ---: | ---: | ---: |
| Wake p50, us | 5.096 | 4.311 | -15.4% |
| Wake p99, us | 10.832 | 9.520 | -12.1% |
| Wake p99.9, us | 22.880 | 25.055 | +9.5% |
| RPS | 2831.46 | 2847.85 | +0.6% |
| MM-switch counter delta | 506590 | 509646 | similar volume |
| Flushing CR3 activations | 253404 | 212 | -99.9% |

Per-run wake p50: baseline 5.096 / 5.096 / 5.080 us; candidate
4.391 / 4.311 / 4.279 us. Per-run p99: baseline 10.639 / 10.832 / 11.184 us;
candidate 9.584 / 9.264 / 9.520 us. Candidate CR3 flush counts: 205 / 212 / 260.
The consistent p50/p99 improvement supports keeping this optimization, but
there is **no demonstrated tail or throughput improvement**. This is a
schbench MM-switch optimization, not evidence that hardware IPI latency fell.

Verification on 5418 passed:

- `make check`: 21 environment tests, 76 R0 library tests, ABI/layout/indexing
  checks and the real ELF-refresh regression;
- R0 clippy with all performance features, warnings denied;
- production-image SMP MPK-on, SMP MPK-off and UP MPK-on application regressions;
- guest PCID/INVPCID both masked off, and PCID on with INVPCID masked off;
- local inactive PCID0 remap and remote **active** PCID0 remap while Linux IRQs
  are disabled; both require fresh data and successful fence completion;
- the three final gflux.elf files byte-match independently stripped vmlinux;
- production R0 symbol inspection has no raw-probe entry/state.

Correctness logs are in the local evidence subdirectory `kernel-pcid-regression/`.
The extra cross-core test uses a private non-global vmap alias of the pinned
test page, changes its PFN, fences init_mm, and checks that the remote kernel
root sees the replacement. The PCID-without-INVPCID case specifically exercises
the all-context PGE-toggle fallback while cached PCIDs exist.

## Follow-up: minimum ring0 x2APIC probe

`raw-ipi-bench` is an optional R0-only build feature. Its source and assembly
are in `tests/r0/raw_ipi.rs` and `raw_ipi_entry.S`; no probe state or gate is
present in production. AP1 and AP2 remain in ring0 before normal boot, one
outstanding IPI, 64 warmups, 1024 samples. No Linux, CPL3 dispatch, syscall,
PKRU, FPU or common IRQ dispatcher is involved. Both cores are busy; no
sidecar timer is running. The sender retains production MFENCE/LFENCE ordering.

Three untraced boots pinned to physical CPUs20,4,5, with backend CPU0:
`evidence/gflux-raw-ipi.cxpkMONe/`. Each cell is the median of three run medians.

| Stage | TSC ticks |
| --- | ---: |
| ICR call (fences, register preparation, WRMSR and stamps) | 778 |
| Send to earliest stamped R0 entry | 2804 |
| Entry to post-EOI stamp | 442 |
| Post-EOI stamp to resumed polling loop | 408 |
| Send to receiver resuming | 3686 |
| Sender observes completion | 4222 |

Per-boot send-to-resume medians: 3684 / 3694 / 3686. These are invariant TSC
ticks, **not** dynamically scaled core-clock cycles. Entry stamping follows
three register pushes. Resume stamping includes polling-loop detection, not
IRETQ alone. Do not add independent medians or call these hardware propagation
alone. The minimal paths differ from the production and CPL3 probes; they
establish a lower-layer comparison, not a subtractable per-stage attribution.

A separate traced boot (`trace.data`, `trace.txt`, `traced.log`) collected
112954 events on CPUs4,5,20. It observed **zero** intercepted MSR 0x830 (ICR)
and **zero** intercepted MSR 0x80b (EOI), no EOI-induced exits, and all 26
APICv inhibit records had mask zero. Other exits exist over boot and idle:
39410 I/O, 9959 external interrupts, 3021 EPT misconfig, 2032 CR accesses,
794 EPT violations, 561 exception/NMI, 413 CPUID, 126 MSR writes, 31 HLT,
14 PAUSE, 13 APIC writes, 10 MSR reads, 4 pending-interrupt, 2 WBINVD,
1 preemption-timer. These counts do not identify the cause of an individual
tail sample. Traced timings are excluded from the three-run table.
All 13 APIC-write exits are on the BSP, not the two raw-probe workers.

An important primary-source comparison is Intel's
[2022 IPIv KVM patch cover letter](https://patchew.org/linux/20220419153155.11504-1-guang.zeng@intel.com/):
its two-vCPU polling kvm-unit-tests IPI experiment reports mean 3644.8 cycles
with x2APIC IPIv enabled, versus 4337.85 without. This is the same order as our
minimal result, **not a matched platform/metric or proof of a hardware floor**.
It reinforces that Shinjuku's direct-APIC/Dune result should not be assumed to
be the latency guaranteed by KVM IPIv. There is still software overhead above
our raw path, and no host hardware setting was changed in this follow-up.

## Follow-up: retain Linux's borrowed active_mm

The next R3 change removes the user -> idle -> same-user root round trip.
`enter_lazy_tlb()` now retains the borrowed hardware root. Generic Linux
`context_switch()` transfers/grabs `active_mm`; `finish_task_switch()` drops
that reference only after a replacement root has been selected. The build
requires `CONFIG_MMU_LAZY_TLB_REFCOUNT`. `kthread_use_mm/unuse_mm` use the same
lifetime contract. R0 still holds and invalidates the active capability; no
lazy CPU is omitted from shootdowns. The redundant second MM switch in
`__switch_to()` is removed, but task-return invalidation remains there.

Explicit `gflux_aspace_switch(NULL)` still selects the kernel template. Return
records continue to use the actual selected root rather than infer it from
`current->active_mm`. R0's interface, permissions and MM reference protocol
are unchanged. The reference Flux source also avoids ordinary kernel-thread
switches back to its default host-mm; its host-proc lifecycle differs, so we
use Linux's native mm_count contract rather than copy that mechanism.

Three matched 30-second pairs, AB / BA / AB, physical CPUs unchanged:
`evidence/gflux-schbench-ab.FRL4Znz0/`. Here the baseline **already includes
kernel-PCID retention**. `GFLUX_AB_LAYER=r3` checks that the actual ISOs contain
identical R0 binaries and different R3 binaries. The frozen R0 is
`c9ef27bc8a0ddfd970cdde9620fa24738abf181b35cc9d96d0323e1d6a8fd724`.
The `/init` ELF extracted from both embedded gzip/newc initramfs images is
1,299,928 bytes with identical SHA256
`7d4f20c900948ca3137af72f9c8ccaf047c7a2aeafacff7bcd1e05892f6fe9d8`.
No benchmark alignment, compiler options, CPU placement or host configuration
changed; no build ran concurrently with timings.

| Metric | Kernel-PCID baseline | Borrowed active_mm | Change |
| --- | ---: | ---: | ---: |
| Wake p50, us | 4.263 | 3.748 | -12.1% |
| Wake p99, us | 9.392 | 9.072 | -3.4% |
| Wake p99.9, us | 26.912 | 21.407 | -20.5% |
| RPS | 2845.06 | 2842.48 | -0.1% |
| R0 syscall delta | 513264 | 2462 | -99.5% |
| MM-switch delta | 509144 | 0 | eliminated in measured bracket |
| TLB IPI delta | 346 | 1715 | more CPUs retain the shared application mm |
| Full TLB flush delta | 498 | 1871 | corresponding shootdowns retained |

Values are medians of three per-run metrics, not pooled percentiles. Baseline
p50: 4.263 / 4.263 / 4.295 us; candidate: 3.716 / 3.748 / 3.812 us. Baseline
p99: 10.896 / 9.328 / 9.392 us; candidate: 9.584 / 9.072 / 8.623 us. Baseline
p99.9: 28.640 / 22.175 / 26.912 us; candidate: 21.407 / 20.320 / 21.983 us.
All three candidate MM-switch deltas are zero. There is no throughput gain.
The p50 reduction is consistent; tails need longer sampling before claiming
a general bound. Do not equate this schbench result with faster APIC delivery.

The increased shootdown count is a real tradeoff, not an instrumentation bug:
borrowed roots remain hardware-active during idle, so page-table changes must
still reach those CPUs. The sequential counter bracket includes initialization
and reporting, not just a warmed steady-state workload. Optimizing this cost
must preserve invalidation and teardown correctness.

Validation passed on 5418: `make check` (21 environment / 76 R0 tests plus
ABI/layout/ELF checks), SMP MPK-on, SMP MPK-off, UP MPK-on, PCID on without
INVPCID, and both PCID/INVPCID off. New runtime assertions check 32 lazy/resume
pairs produce zero MM-switch/CR3-flush deltas; fault return under both borrowed
and explicitly selected kernel roots; remote PTE replacement while a CPU has
`current->mm == NULL`, borrows the test root, and masks Linux IRQs; and final
mm_count/PGD reclamation after ordinary kernel work drains borrowed references.
The remote lazy-root case observed a real R0 TLB IPI and flush in all SMP
variants. Raw correctness logs are in local `lazy-mm-regression/` under the
evidence directory. No Flux module was loaded and the changes remain uncommitted.

## Follow-up: per-CPU IPI action and conditional GS repair

Two separately measured changes, with no host configuration changes:

1. R3's IPI line used `handle_simple_irq`, a global descriptor lock and shared
   spurious-IRQ counters. Its registered action was empty, and actual IPI work
   ran outside that action. It now uses `handle_percpu_irq`, `IRQF_PERCPU` and
   `IRQF_NO_DEBUG` (the generic flag for excluding per-CPU IPIs from shared-line
   runaway detection). Real IPI work is the IRQ action. IRQ entry/exit, per-CPU
   interrupt statistics, trace hooks and the software masking protocol remain.
   The ineffective shared-line affinity callback is removed: an IPI targets an
   explicit CPU, not a mutable device affinity mask.
2. R0 reads inactive `IA32_KERNEL_GS_BASE` and only writes it if it differs from
   the registered R3 base. It still repairs an application's segment-selector
   clearing of GS. No temporary SWAPGS/WRGSBASE ownership window is introduced.

Each experiment used three matched boot pairs (AB / BA / AB), MPK-on, physical
sender CPU4, receiver CPU5, sidecar CPU20, third Linux CPU21. The benchmark is
the unchanged 64-warmup/1024-sample production R3 kernel-thread IPI test. The
runner now explicitly pins backend threads to CPUs0-3 and disconnects stdin.
No builds ran concurrently. Actual embedded binaries were extracted and
checked: identical R0 for the IRQ experiment, identical R3 for the GS experiment.

| Experiment | Baseline send-to-resume median | Candidate | Per-pair reduction |
| --- | ---: | ---: | --- |
| Per-CPU IPI action | 5974 | 5880 | 94 / 66 / 58 ticks |
| Conditional GS repair, on top of per-CPU IRQ | 5766 | 5634 | 158 / 132 / 98 ticks |

Units are invariant TSC ticks; cells are medians of three run medians, not
pooled samples. Per-CPU action logs: `percpu-ipi-ab.4OAFBZX7`; GS logs:
`gs-check-ab.tSAZsyQz`, under remote and local evidence directories above.
The baseline shift between experiments demonstrates why unrelated boot medians
must not be subtracted to assign stage costs or compute a combined speedup.

For the per-CPU change, send-to-callback moved from 5520 to 5314, but
callback-to-resume moved from 442 to 558: placing the callback inside the real
IRQ action moves generic action-exit work **after** its timestamp. Only the
whole-path improvement is meaningful. Sender-observed median stayed at 6332.
This removes a real cross-core serialization point, but the single-pair test
does not establish a scaling gain under simultaneous IPI streams.

For conditional GS repair, send-to-callback medians were 5214 -> 5086,
callback-to-resume 550 -> 550, send-to-resume p95 5844 -> 5720 and
sender-observed 6148 -> 6010. Both variants still have millisecond-scale maxima;
these small central-latency gains do **not** resolve the long tail.

A separate GS-candidate trace collected 165819 events over boot/regression/idle.
It observed zero intercepted MSR reads/writes for `0xc0000102` (inactive GS),
`0x830` (ICR) and `0x80b` (EOI), and no EOI-induced exits. All 17 APIC-write
exits were on the BSP. There were other exits, including external interrupts,
I/O, EPT, exceptions, PAUSE and preemption timers; this is not a claim of an
exit-free VM or an attribution of any particular outlier. Traced timings are
excluded from the paired results.

`make check` and MPK-on (four Linux CPUs), MPK-off and UP runtime regressions
passed. The SMP test verifies the descriptor is per-CPU, callback CPU/stack/IRQ
state, and 128 callbacks on four Linux CPUs. Existing pending/coalescing tests
check exact per-CPU IRQ-stat increments; GS clearing/repair, fault, fork,
return-window and MM-lifetime regressions pass. No claim about a new 16-core
schbench speedup is made from these IPI-only measurements.

## Follow-up: synchronous success logging caused an IPI tail

The approximately 2.2-million-tick IPI spikes above have a concrete software
cause in the tested cases. `assist_committed()` printed the first successful
return assist on each CPU **before restoring PKRU and completing the interrupted
return**. `serial::write()` takes the global TX spinlock and polls/writes COM1
one byte at a time while local hardware interrupts remain masked. These port
I/O operations require emulation. This was not APIC propagation latency.

The fix removes that success message and its otherwise unused per-CPU count;
root/task/PKRU validation, register restoration and notification handling are
unchanged. Smoke no longer depends on a chance interrupt producing a log line.
The explicit five-phase committed-return test still requires successful assist
and verifies restored state. Fatal/rejected-return diagnostics remain enabled.

Six alternating boot pairs, frozen identical R3, only this R0 change:
`evidence/quiet-return-ab.sgOFgZTJ/`. Same CPU4 -> CPU5 direction, 64 warmups and
1024 measured samples per boot. No builds or tracing ran concurrently.

| Pair | Baseline receiver success log between SMP test and IPI report | Baseline maximum ticks | Quiet-return maximum ticks |
| --- | --- | ---: | ---: |
| 1 | yes | 2208558 | 28906 |
| 2 | yes | 2230304 | 29410 |
| 3 | yes | 2238628 | 16558 |
| 4 | yes | 2217328 | 17850 |
| 5 | no | 23664 | 17228 |
| 6 | yes | 2223470 | 18246 |

All five baseline runs with the receiver's first success log in that interval
had the million-tick spike. The baseline run without it did not. All six quiet
runs stayed below 29411 ticks (about 14.7 us at the approximately 2 GHz TSC).
The baseline worst was about 1.12 ms. These are observed maxima over 6144
samples per variant, **not latency bounds**. Per-run median aggregation changed
from 5714 to 5641 ticks; central latency is not the important result here.

This controlled removal explains one large IPI tail class. It does not prove
that all guest/host interrupt tails, or schbench's long tail, have been solved.
The earlier traced GS-candidate run had its receiver assist log well before
the benchmark and a 27550-tick maximum, consistent with this distinction.

Code review found the analogous once-per-CPU success print in normal exception
delegation. That print and its boolean are also removed; existing path counters
and optional probes remain. This additional cleanup is **not** included in the
paired IPI measurements above, so no isolated exception-speedup claim is made.

An independent 16-Linux-CPU schbench A/B removes **only the assist log** from
the earlier lazy-mm experiment (before per-CPU IRQ/conditional-GS changes),
freezing R3 and `/init`: `gflux-schbench-ab.9ezclfUw/`. Three alternating
30-second pairs yield these medians of per-run metrics:

| Metric | Assist log present | Assist log removed |
| --- | ---: | ---: |
| Wake p50, us | 3.963 | 3.947 |
| Wake p99, us | 8.623 | 8.056 |
| Wake p99.9, us | 14.607 | 12.335 |
| Per-run wake maximum, us | 3485.781 | 3603.604 |
| RPS | 2834.53 | 2852.17 |

Central latency is essentially unchanged. Baseline maxima were
3485.781 / 2004.073 / 3714.704 us; candidate maxima were
3603.604 / 3745.375 / 2025.201 us. Thus **schbench's millisecond tail remains**.
This result must not be conflated with the clear IPI-tail effect. The candidate
logs still show first exception-delegation prints after the schbench start
marker; removing those is a separate cleanup, not a measured explanation of
these remaining maxima. Host process inspection during the run showed no
other substantial CPU workload besides the 17-vCPU QEMU, but does not establish
exclusive host isolation or rule out host IRQ/scheduler interference.

The final source, with both normal-success prints removed, passed `make check`
(21 environment and 76 R0 tests plus ABI/layout checks) and SMP MPK-on,
SMP MPK-off, and UP runtime regressions on 5418. The deterministic five-phase
return-window test, GS repair, SIMD/fault/signal/fork and MM reclamation checks
remain enabled and pass. Logs explicitly contain neither removed success
message; errors and explicit test reports are not suppressed. Local evidence:
`quiet-runtime-regression/`. No commit or host configuration change was made.

## Follow-up: schbench startup placement and missing LLC scheduling domain

An isolated exception-log removal A/B (`gflux-schbench-ab.AWTRzeNh`) confirmed
that removing the second success log is not sufficient to explain schbench's
remaining millisecond maxima. Three-run medians: p50 3.979 -> 3.939 us,
p99 8.088 -> 8.056 us, p99.9 11.344 -> 11.376 us; observed per-run maxima remain
1250.943..3655.797 us versus 2573.699..3953.379 us. No tail improvement is claimed.

The diagnostic patch `tests/apps/schbench-wakeup-trace.patch` modifies only an
independent AE source copy. It splits the batch clock/post/worker-resume times,
records bounded long-wakeup events in memory, and prints after worker joins.
It does not change affinity or exclude cold samples. See `schbench-trace.md`
for instrumentation limits; diagnostic percentiles are not headline results.

The first diagnostic (`wake-trace.dB6TH4O1`) recorded ten >100-us events, no
overflow. The 3.37..3.62-ms samples occurred during worker iterations 1..7.
Batch-to-post was only 0.11..0.21 us, and none overlapped periodic statistics
output. The large interval was after the post, not the waker's batch prefix.
Two further CPU-snapshot diagnostics (`wake-trace-cpu.ai6I8Gp9`) showed:

- run 1: workers 0 and 12 both had millisecond waits while using logical CPU4;
  worker 0 subsequently moved from CPU4 to CPU2. Worker 14 also moved from
  CPU8 to CPU2 after an early long wait. The largest events were iterations 1..7;
- run 2: one >100-us event, 3373.610 us, worker 0 iteration 2, logical CPU7;
- no recorder overflow. Smaller later events exist, so this is not a claim
  that every long wakeup is a startup collision.

AE's `pin_worker_cpus()` sets the message thread's affinity to the **whole**
worker CPU set before pthread creation, and children inherit that set. It does
not pin worker i to CPU i. This is the intended reference configuration, not
a test setup error. Message-thread affinity is applied separately afterward.

There is a relevant architecture-code gap: gFlux uses the generic topology and
does not supply a shared-cache scheduling domain. Its current build has no
SCHED_MC/SMT/CLUSTER domain. `update_top_cache_domain()` therefore sets sd_llc to
NULL, and `select_idle_sibling()` returns its target without the LLC idle-CPU
search. Host CPUs4..19 are physically distinct and all share the L3 whose
sysfs shared_cpu_list is 0-23.

### Controlled LLC-domain experiment, not a production assumption

Only the isolated 17-vCPU copy was changed to provide an SD_SHARE_PKG_RESOURCES
domain spanning its known same-L3 worker set. The code is preserved as local
`experimental-smpboot.c`; **no all-CPU-cache assumption was added to mainline**.
The AE source, original `/init`, CPU affinity, kernel config, R0 binary and host
settings remain unchanged. Three matched 30-second AB/BA/AB pairs are in
`gflux-schbench-ab.AL59CqxB/` (actual embedded R0 equality checked).

| Metric | Missing LLC domain | Known shared LLC domain |
| --- | ---: | ---: |
| Wake p50, us | 3.947 | 4.003 |
| Wake p99, us | 8.335 | 8.880 |
| Wake p99.9, us | 18.655 | 21.343 |
| RPS | 2835.89 | 2834.73 |
| Run 1 maximum, us | 3838.850 | 48.138 |
| Run 2 maximum, us | 643.359 | 44.220 |
| Run 3 maximum, us | 1310.150 | 84.791 |

Quantile/RPS cells are medians of three per-run values. This strongly supports
missing idle-placement information as a cause of the observed extreme tail,
but ordinary percentiles did **not** improve: p50/p99/p99.9 rose slightly in
this experiment. Do not describe it as a universal latency improvement or a
hard maximum bound. A production change needs real cache discovery and a
review of the added idle-search/accounting cost, not a hard-coded shared mask.

The separate read-only `tests/apps/cpu-topology.c` probe successfully ran on
all 16 Linux CPUs (`topology-probe.log`). Guest x2APIC IDs are 1..16; Intel CPUID
leaf 4's L3 entry reports sharing=32 (`eax=0x7c07c163`), consistent with one
cache group for this virtual APIC-ID range. Thus useful cache information is
already exposed to this guest; gFlux's scheduler topology does not consume it.
The probe and host sysfs observation support a real discovery implementation;
they do not justify assuming the same topology on every deployment or AMD CPU.

## Follow-up: CPUID-derived topology implementation

The working tree now discovers each CPU's highest data/unified cache at startup
and constructs symmetric, NUMA-node-scoped sibling masks. It registers an LLC
domain plus the node domain with Linux's scheduler. There is no fixed all-CPU
mask, change to R0's ABI, CPUID query or new lock in the wakeup/IRQ path.

The decoder follows
[Intel's topology enumeration paper, section 1.4.1](https://cdrdv2.intel.com/v1/dl/getContent/775917)
and [Linux 6.6 x86 cacheinfo](https://raw.githubusercontent.com/torvalds/linux/v6.6/arch/x86/kernel/cpu/cacheinfo.c):
enumerate deterministic cache leaves per CPU, round the sharing count up to an
APIC-ID width, prefer valid 0x1f/0xb extended APIC IDs, and match the full four
cache-parameter registers as well as the ID range. Matching cache level/index
alone is not sufficient. Missing/malformed enumeration and non-Intel vendors
currently retain singleton groups; this is not an AMD cache-topology decoder.

Validation on 5418:

- host-side C decoder tests cover APIC IDs beyond eight bits, sparse IDs,
  non-power-of-two sharing, leaf 0x1f preference/0xb fallback, legacy IDs,
  mismatched cache registers, unsupported vendors and bounded enumeration;
- SMP MPK-on/off boot/runtime regressions identify three CPUs in one group;
- a synthetic vendor-masked guest boots with three fallback groups, and a
  guest with L3 masked off boots with three known private-cache groups;
- UP regressions pass; the SMP topology code is not linked into UP;
- runtime tests check self-membership, valid CPU masks, symmetry and node
  scoping. These runtime systems have one NUMA node; no physical AMD or
  multi-node machine is claimed to have been tested.

These checks retain fault/return-window, GS repair, SIMD, fork and MM-lifetime
regressions. Existing unrelated gflux_start init-section warnings remain;
no new topology section mismatch was reported. `compile_commands.json` was
refreshed from the completed 5418 MPK-on build (1755 entries, including the new
topology source), without local compilation.

### Matched native-discovery performance

Three 30-second AB/BA/AB pairs: `gflux-schbench-ab.BoEyxOuC/`. Both ISOs contain
identical R0 SHA256 `2667df4fb847d6986f25316537928879b06339c23dd4427160411838f4c4cccf`
and the same unmodified `/init` benchmark. The candidate R3 is
`47344158d4f8ea59afd44010262031461b70e57033ab5eff8ca553f95f87a677`.
Physical CPU binding, MPK/configuration and host settings are unchanged, and
there was no concurrent compilation. The isolated 17-vCPU experiment still
uses its earlier R0/IRQ implementation, so this measures topology alone, not
an aggregate benchmark of every later IPI change.

| Metric | No LLC discovery | CPUID discovery |
| --- | ---: | ---: |
| Wake p50, us | 3.947 | 4.019 |
| Wake p99, us | 8.271 | 8.367 |
| Wake p99.9, us | 21.791 | 21.343 |
| RPS | 2849.97 | 2883.39 |
| Run 1 maximum, us | 2956.736 | 376.564 |
| Run 2 maximum, us | 1089.277 | 123.002 |
| Run 3 maximum, us | 3948.204 | 32.774 |

Quantile/RPS cells are medians of per-run values. The observed extreme tail
improves in all three pairs, but maxima are not guarantees and p50 regresses
by about 72 ns. Candidate p50 values: 4.019 / 4.003 / 4.019 us, versus
3.955 / 3.947 / 3.947 us. Notification-send counter medians decrease from 494
to 395; these sequential snapshot brackets also include setup/reporting.

A relevant **inference**, not a cycle attribution: correct shared-cache IDs
affect more than idle search. Linux `ttwu_queue_cond()` previously returned
early at its cross-cache check; shared-cache targets also require the remote
nr_running check before choosing asynchronous activation. This is a plausible
part of the small central-cost change. No generic scheduler semantics were
bypassed to recover those nanoseconds, and no broad latency win is claimed.

## Follow-up: asynchronous wake-list versus direct activation

An optional `SCHBENCH_WAKE_QUEUE_AB` PID1 wrapper runs the unmodified benchmark
in fresh forked children inside one guest image, toggling only the guest's
debugfs TTWU_QUEUE flag in on/off, off/on, on/off order. All six children
completed and the original enabled flag was restored (`restored=1 result=0`).
No host scheduler/KVM setting was changed. This is a route-selection diagnostic,
not a proposed global feature-disable default.

`wake-queue.0vsYhJXd/`, medians of three 30-second runs per mode:

| Metric | Wake-list enabled | Direct activation |
| --- | ---: | ---: |
| Wake p50, us | 4.567 | 4.184 |
| Wake p99, us | 10.287 | 9.616 |
| Wake p99.9, us | 15.855 | 15.568 |
| R3 notification-send count | 2775 | 112 |
| RPS | 2563.55 | 2563.37 |

The new wrapper/fork lifecycle and linked program layout differ from the older
single-run PID1 images; absolute throughput/latency must not be compared across
those images. Only this same-image toggle comparison isolates the feature.
The wrapper's ordinary and diagnostic configurations compile with
`-Wall -Wextra -Werror` on 5418. Diagnostic setup/teardown are outside the timed
benchmark but inside some counter brackets.

The relevant Linux path permits wake-list publication while the remote task
still has on_cpu set, after it has dequeued itself. This avoids waiting on the
sender, but can require an IPI before the target reaches its polling idle loop.
The direct path instead retains the existing acquire wait and runqueue locking.
The observed drop in notification sends is consistent with this mechanism;
the measurements do not attribute every saved cycle to an IPI.

### Cache-local-only experiment

Only the disposable 17-vCPU copy's `ttwu_queue_cond()` was changed to decline
asynchronous activation after its shared-cache check. CPU-active/affinity checks
and the cross-cache asynchronous path are unchanged. No ordering, on_cpu wait,
IRQ-enable state or queue operation was deleted. The exact experiment diff is
`tests/r0/cache-local-wake-experiment.patch`, **not** a production patch or an
architecture hook. Mainline `kernel/sched/core.c` remains unchanged, SHA256
`3e50073f3f629ba54fc642115b3eb14d88fb1376e020d0a80731a2cf4832e8f6`.

Three separate matched 30-second AB/BA/AB boots using the original single-run
PID1 benchmark: `gflux-schbench-ab.WH6whvQ5/`. R0 binaries are identical; CPU
binding, R3 configuration and original `/init` are unchanged. No compilation
ran during measurement.

| Metric | Stock shared-cache policy | Direct cache-local policy |
| --- | ---: | ---: |
| Wake p50, us | 4.003 | 3.804 |
| Wake p99, us | 8.207 | 7.543 |
| Wake p99.9, us | 14.896 | 13.903 |
| R3 notification-send count | 350 | 187 |
| RPS | 2880.26 | 2896.65 |

Per-run p50: baseline 4.003 / 4.019 / 3.955 us; candidate
3.796 / 3.804 / 3.812 us. Per-run maxima: baseline
111.682 / 53.098 / 74.645 us; candidate 34.508 / 34.222 / 43.339 us.
These are observed values, not bounds. The scoped experiment improves p50 by
about 5% and p99 by about 8%, with a much smaller send-count reduction than
the forked global-toggle diagnostic. Neither means the hardware IPI is faster.

A minimal generic opt-in hook preserving other architectures' default policy
was requested from the user; it is **not applied**. Before any production
adoption, review sender CPU time/overcommit tradeoffs and regress cross-cache,
affinity, fork/MM and interrupt paths. The temporary scheduler source change
is restored after preserving the experiment image and diff.

## Integrated working-tree baseline versus fresh native Linux

While the generic wake-policy hook remains unapproved, the complete current
R0/R3 implementation was synchronized into the isolated experiment copy.
Only the four previously authorized capacity overrides remain: Rust/UAPI
MAX_VCPUS=17, linker per-CPU allocation=17 and bootstrap PDE end=21. Main-tree
capacity stays 16. Earlier probe source variants were preserved separately.
Generic `kernel/sched/core.c` is unchanged (SHA256 `3e50073f...8f6` above).

This integrated image includes kernel PCID retention, borrowed active_mm,
per-CPU IPI actions, conditional GS repair, quiet successful runtime paths and
CPUID-derived cache topology. It **does not** include direct-cache-local TTWU
policy or a runtime TTWU_QUEUE override. The original fixed-libc `/init` from
rootfs-diag remains the workload; no diagnostic wakeup patch is used.

Fresh 5418 native compilation used the AE Makefile-equivalent GCC O2 flags on
the same benchmark source (SHA256 `8ea7f5...f13` above). Native binary SHA256:
`fe3b79cc059778364e67c82c4b04a10c41f75c541e6f87c79c6d0f5d4b612da4`.
Integrated ISO: `acf5617a2272ca4418c4f8fbb418959e8094366f171aaf9693d50e43ad9fe0d2`.
Three alternating 30-second pairs, order Linux/gFlux, gFlux/Linux, Linux/gFlux,
with no concurrent compilation or QEMU. Data: `integrated-native.9RAIF0hK/`.

| Metric | Native Linux | Integrated gFlux |
| --- | ---: | ---: |
| Wake p50, us | 5.383 | 4.003 |
| Wake p99, us | 16.927 | 7.800 |
| Wake p99.9, us | 20.128 | 11.664 |
| Request p50, us | 3346.432 | 5136.383 |
| RPS | 4279.30 | 2869.14 |

Cells are medians of three per-run metrics. gFlux wake maxima were
72.004 / 282.256 / 625.175 us; native maxima were
3359.879 / 98.243 / 361.253 us. No outliers were removed. The first gFlux run
recorded zero MM_SWITCH/CR3-flush deltas and 344 R3 notification sends.

Both workloads use physical CPUs4..19. gFlux additionally dedicates CPU20 to
the sidecar; QEMU backend threads use CPUs0..3. Native uses host glibc/dynamic
linking and Linux 6.8; gFlux uses the fixed Flux libc/static linking and Linux
6.6 with MPK. This is a same-host system comparison, not an identical-binary
or equal-idle/power-policy comparison. Wake percentiles are favorable here,
but throughput is still lower. The longer matrix-work request time and the
previous alignment/static-link controls preclude assigning the RPS deficit
to IPI or scheduler latency alone. Historical Flux remains historical only;
no Flux module was loaded for this refresh.

### Current standard-image cross-core IPI refresh

Three 1024-sample/64-warmup boots of the current standard MPK-on image, physical
CPU4 -> CPU5, no Linux signal: `gflux-r3-ipi.7p64nOKr/`.

| Stage | Median TSC ticks | p95 TSC ticks |
| --- | ---: | ---: |
| Send call | 1460 | 1472 |
| Send to callback | 5092 | 5134 |
| Callback to resumed receiver | 560 | 636 |
| Send to resumed receiver | 5646 | 5718 |
| Sender observes completion | 5996 | 6120 |

Each column is the median of three per-run metrics, not additive stage
quantiles. Per-run full-path medians: 5784 / 5612 / 5646; maxima:
16760 / 20852 / 37088 ticks. This is a pinned kernel-thread receiver, not an
application-domain interrupt-return benchmark or a hardware-only floor.
The generic scheduler hook remains unapplied and no changes were committed.

## Rejected experiment: compact private kernel-IRQ xstate

The candidate replaced only the temporary kernel-IRQ XSAVE/XRSTOR pair with
CPUID-gated XSAVEC plus compacted XRSTOR. Task, signal and exception images
kept their standard format and standard-only validation. The private helper
bounded the compacted image to one page, checked its exact enabled-state mask,
excluded PKRU and retained reserved-header validation and exception fixups.

This choice followed [Intel SDM volume 1, sections 13.8–13.10](https://cdrdv2-public.intel.com/789574/253665-sdm-vol-1.pdf):
XSAVEC uses init optimization but not modified optimization. XSAVEOPT was not
used for temporary stack slots, whose prior contents cannot be relied on.
CPU capability gating also applies to compacted XRSTOR; this was not an
instruction substitution applied unconditionally to all x86 CPUs.

Three matched MPK-on cross-core IPI boot pairs, unchanged R0, physical CPU4 ->
CPU5, original 64 warmups/1024 samples: `irq-xsavec-ab.GB2I0zx8/`.

| Metric, TSC ticks | Standard snapshot | Compacted candidate |
| --- | ---: | ---: |
| Send to callback median | 5148 | 5104 |
| Callback to resume median | 558 | 560 |
| Send to resume median | 5694 | 5668 |

Per-pair full-path medians: 5694 -> 5668, 5648 -> 5630, 5774 -> 5704.
The aggregate reduction is about 0.5%, too small to justify the extra private
format and restore path here. This measures the complete candidate, including
its helper calls/validation; it does not isolate instruction latency or prove
that all FPU preservation cost is negligible.

The experimental correctness tests passed on 5418 with XSAVEC enabled and
with the guest feature masked off: poisoned-buffer reuse, nested snapshots,
non-default MXCSR and x87 control/data, initial state, XMM/YMM/ZMM/opmask state,
and unchanged signal-format validation. A further 32-round **real cross-core
IPI** test deliberately clobbered the receiver's SIMD/x87 registers inside the
callback and verified restoration after return. Both compact and fallback
formats passed; no physical AMD result is claimed.

The runtime candidate was withdrawn. Its complete source is preserved under
local `irq-xsavec-candidate-sources/`, and the reusable
`tests/r0/irq-xsavec-experiment.patch` applies only as an opt-in experiment.
No compacted IRQ format, helper or test-only assembly remains in production.

One independently useful fix remains in `asm/fpu.h`: the XSTATE_OP macro's
argument no longer substitutes its named asm operand label. Previously a
caller variable named `error` changed `[err]` to `[error]` while the asm string
still referenced `%[err]`, causing compilation failure. The ordinary save
wrapper now uses `error` to exercise that binding, while restore still uses
`err`. The obsolete host-SIGSEGV explanation was corrected to describe native
R0 fault delegation. Restored standard-path `make check` and MPK-on application
regressions passed; no performance gain is claimed for this macro/comment fix.

## Unapplied wake-policy hook: preparation and verification

`tests/r0/cache-local-wake-proposal.patch` now packages the proposed generic
hook and gFlux override. It remains **unapproved and unapplied to the main
tree**, and is not in the production Linux patch series. Unlike the earlier
experiment patch, the generic hook defaults to the original policy.

`tests/test-wake-hook.py` applies the proposal only to temporary fixtures, then
extracts the actual original/proposed predicate and architecture override.
On 5418, original/default/gFlux variants each passed 96 combinations of CPU
activity, allowed affinity, cache sharing, current/target CPU and runnable count.
The generic default's predicate .text was byte-identical to the original with
the build-host GCC/O2 configuration. This is a policy-selection/compilation
check, not a proof of concurrent scheduler correctness or all architectures.

The disposable 17-vCPU copy was separately built with the draft hook and
GFLUX_SELFTEST enabled. Runtime regressions passed with 16 Linux CPUs, one
discovered cache group and 512 correctly placed, IRQ-disabled callbacks, plus
pending/coalescing, fault, signal, fork, GS/MPK and MM-lifetime tests. A guest
model with L3 disabled reported three private-cache groups and also completed
application regressions, exercising the retained cross-cache path. This is
not a physical multi-socket or overcommit test.

Logs: `wake-hook-proposal/` in the local evidence directory, with the draft
regression ISO on 5418 under `evidence/wake-hook-proposal/regression.iso`.
The temporary source/configuration changes are restored and rebuilt after
testing. Main `kernel/sched/core.c` and `arch/gflux/include/asm/smp.h` remain
unchanged. Approval is still needed before integrating this policy hook.

| Frozen ISO | SHA256 |
| --- | --- |
| current-ready.iso | e29764c85403ab2d823fac85db2b05e4a1ffc7d615fa6ca2185055744407641b |
| production-fresh.iso | b746693e6689261b14061869098a23edc16ff7800989da119fd33a5b2760d162 |
| direct.iso | ce921591f10fc661885ff3ccd63488501d6c72eba45ee42dd5e8e95841af63c2 |
| direct-early.iso | 5b7b4a2c26918c95f7d4f6309455712ac3cb05e2357dafe74ced2952af220e98 |
| diagnostic-fresh.iso | 3b60ce84cc1bc551fc35043619aa8fcf2e8e6d724f812b789ea39775b7a95422 |
| alignfn.iso | 28ecf13e7270ac81c1f8612f8df9eb94b77edf85c79144f8ada96874d87e85e1 |

## Approved cache-local wake policy integration (2026-09-25)

The user approved the minimal generic hook. The preceding preparation section
records the historical, pre-approval state; it is no longer the current status.
The generic hunk is now maintained separately as
`patches/linux/0002-sched-cache-local-wake-policy.patch`, and gFlux selects
direct same-LLC activation in `arch/gflux/include/asm/smp.h`. The default
remains unchanged for other architectures. Cross-cache offload, CPU activity,
affinity, on_cpu acquire waiting and runqueue locking are retained. No R0 ABI
or production vCPU capacity change is included.

Both build entry points now validate every patch in `patches/linux/series`.
The policy test reconstructs the original predicate by reversing the generic
patch in a temporary fixture, rather than applying an obsolete draft. On 5418,
all three 96-case matrices and the default/original machine-code equality
check passed. Integrated `make check` and MPK-on application, fault, signal,
fork, MM-lifetime and SMP regressions passed. The local compilation database
was refreshed from the completed remote build (1755 entries, no local build).

Performance A/B uses fresh images from the isolated 17-vCPU copy: the same
R0 binary, 16 Linux workload CPUs plus the sidecar, unchanged MPK-on config,
and the original diagnostic-wrapper init binary (SHA256
`7d4f20c900948ca3137af72f9c8ccaf047c7a2aeafacff7bcd1e05892f6fe9d8`).
Only the generic policy hunk is removed for the baseline; the unused gFlux
inline override has no caller there. The disposable source and build output
are then restored to the integrated policy before benchmarking. No host
tuning or Flux module loading is performed.

Three 30-second AB/BA/AB pairs completed in `gflux-schbench-ab.pWGWx3Po/`.
Values below are medians across the three per-run summaries, not pooled
percentiles. Physical pinning remains sidecar 20, message 4, workers 5-19,
with the QEMU backend on 0-3. The common worker affinity mask is unchanged.

| Metric | Original policy | Integrated policy |
| --- | ---: | ---: |
| Wake p50 (us) | 4.043 | 3.844 |
| Wake p99 (us) | 8.120 | 7.463 |
| Wake p99.9 (us) | 14.383 | 12.816 |
| Average requests/s | 2871.88 | 2883.34 |
| NotifySend calls per run | 354 | 187 |

Per-pair wake p50: 4.043 -> 3.844, 4.043 -> 3.828, 4.011 -> 3.852 us.
Per-pair p99: 8.120 -> 7.463, 8.152 -> 7.080, 7.992 -> 7.511 us.
Per-pair p99.9: 14.383 -> 14.800, 13.839 -> 11.632, 14.639 -> 12.816 us.
Run maxima: baseline 73.687/76.476/59.309 us, candidate
62.875/53.768/72.034 us. Thus p50 (-4.9%) and p99 (-8.1%) improve in all
three pairs, but extreme-tail improvement is not uniform. Throughput changes
only +0.4%; this does not resolve the separate application-throughput gap.

NotifySend is the software-send syscall counter, not the total number of
delivered hardware interrupts: sidecar timer notifications are counted
separately in the broader notification path. Its reduction does not establish
that hardware IPI latency decreased or explain all of the median improvement.
This is an end-to-end policy result, not an isolated hardware-latency result.

Fresh baseline ISO SHA256:
`ddd1e68e8e698b86d7c22864631f7e7ed2f446b45fdc26a7b02b16ffe8f45825`.
Integrated candidate ISO SHA256:
`14952ee8064e39f7814a252605b51283399abcac81225b770ba1e127b126a7a6`.
Both are retained on 5418 in `evidence/wake-integrated/` under the isolated
schbench workspace. The A/B harness verified identical embedded R0 binaries
and distinct R3 binaries before starting any timed run.

The integrated MPK-on cross-core R3 IPI microbenchmark was also repeated
three times before starting any further compilation. Evidence:
`gflux-r3-ipi.xVm5jKKT/`, physical CPUs 20/4/5/21 (sidecar/sender/receiver/other).
Median-of-run medians, in TSC ticks: send call 1486, send-to-handler 5152,
handler-to-resume 554, send-to-resume 5710, sender-observed completion 6112.
Full-path run medians were 5714/5704/5710; p95 values 5788/5792/5786.
This still measures a kernel-thread receiver and includes the production R3
delegation/return path. It is not a hardware-only latency or an app-domain
receiver test. The prior independent full-path median was 5646 ticks; these
unpaired runs provide no evidence that the policy hook speeds up an individual
IPI. Its measured benefit is in schbench's wakeup path.

Final MPK-off and UP rebuilds and application regressions also passed.
Standard regression images are `build/wake-integrated-{mpk,off,up}.iso` in
`/tmp/gflux-build.pJfdnPJQ` on 5418. Logs are retained in the local evidence
directory under `wake-integrated/`; the policy test and complete `make check`
logs are included. Production capacity remains 16 vCPUs; only the isolated
schbench copy uses 17. The default standard ISO is restored to the MPK-on
SMP image at handoff.
