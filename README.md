# gFlux

Source repository for the gFlux native guest-kernel and Linux-runtime work.

## Source layout

- `gflux-r0/`: Rust guest kernel.
- `gflux-r3/`: Linux tree with the `arch/gflux` backend.
- `gflux-env/`: Rust host-side CLI.
- `userspace/oci-init/`: guest userspace OCI init and its virtio transports.
- `scripts/`: production build and launch entry points.
- `tests/`: application tests, standalone ABI checks, and test drivers.
- `third-party/glibc/`: the original Flux-modified glibc (Git submodule).

R0's privileged x86 sources are flat under `gflux-r0/src/`, with reusable
policy in `gflux-r0/src/lib/` and feature-gated timing probes in `src/perf/`.
Modules use direct responsibility names
(`cpu.rs`, `exception.rs`, `mm.rs`, `syscall.rs`). The coupled AP/notification state machines remain in
`smp.rs`; they are not split into a nested `smp/` hierarchy. R3 C callers use
`arch/gflux/include/asm/r0_call.h` for tagged native SYSCALL operations, including
notification sends. `syscall.rs` owns MSR setup, shared authorization and operation
dispatch. Handler registration and notification polling retain their frame-oriented
interrupt gates; there is no INT compatibility transport for R0 syscalls.

Kernel-linked R3 tests live in `gflux-r3/arch/gflux/tests/`; Kbuild selects them
with `CONFIG_GFLUX_SELFTEST` and writes objects to the selected `O=` directory.
Project-level `tests/abi/` contains standalone ABI checks, while `tests/apps/`
contains guest programs, init fixtures and launch data. Test and benchmark
drivers live directly under `tests/`; production build and
launch scripts remain in `scripts/`. OCI init is a guest application, not an
architecture host-filesystem backend.

R3 entry ownership is explicit: `kernel/irq.c` handles notifications,
`kernel/exception.c` handles synchronous faults, `kernel/fpu.c` owns FPU
lifecycle, and `kernel/return.c` implements the committed return protocol.
`mm/return.c` owns task/mm restore mappings and deferred reclamation.
IRQ and exception source classification is shared in `include/asm/entry.h`.
See [R3 entry and timer protocol](../docs/architecture/native-entry.md).
The [R3 source-layout guide](gflux-r3/arch/gflux/README.md) documents file
ownership, include groups and remote-generated local `compile_commands.json`.

The default build is the native x86-64 `gflux.elf`, not a host-linkable
`gflux.o`. There is one native `defconfig`, no PE output or Env syscall ABI.
FNET and SPDK sources and headers remain in place; this cleanup does not
enable or validate those legacy backends.

## Build and checks

To try interactive OCI bash on 5418, run `./scripts/playground.sh` from a
local terminal. It deploys, builds remotely and starts an independent home-based
playground; see [playground instructions](playground/README.md).

R0's compiled bootstrap checks live in `gflux-r0/src/selftest/`; optional
instrumentation lives in `gflux-r0/src/perf/`. Its sole IPI microbenchmark is
`ipi-bench`, driven by `tests/bench/bench-ipi.sh`; see [measurement boundaries](../docs/benchmarks/ipi.md).
The raw and old bootstrap IPI timing loops are retired, not compatibility modes.

```sh
make doctor
make check
make build-r3-image
```

Run scripts describe their required environment variables. Linux import
provenance remains in `gflux-r3/GFLUX_BASELINE.md`.

For an OCI image with a high-RAM R3 lease, set `GFLUX_R3_MEMORY=16G` when
running `scripts/build-oci-image.sh` and give QEMU enough RAM above its PCI
aperture (for example, `--memory 32G`). The build writes
`gflux.r3_mem=16G` into the ISO's Multiboot command line; change the value
without changing the R0/R3 memory layout. R0 selects a backed, contiguous
2-MiB-aligned region from the Multiboot E820 map and fails at boot if the
request cannot fit. Without this parameter, the legacy low-RAM lease is
retained. The R0 supervisor alias covers addresses through 64 GiB, using
1-GiB leaves above the 4-GiB PCI aperture; hosts must expose `pdpe1gb`.
The address range is a mapping ceiling, not an automatic 64-GiB allocation.
Record the actual `Linux RAM lease` line and R3 `MemTotal` for every run.

gFlux kernels default to `CONFIG_GFLUX_COMPACT_CODE=y`: SMP small PIC uses GOT
references for zero-based per-CPU symbols; UP uses image-relative symbols.
The linker enforces an image size below 2 GiB. Modules retain their large
non-PIC model. Disable this option for
comparisons against the previous large PIC kernel. Performance images should
disable `CONFIG_GFLUX_SELFTEST` and the MM probe options.
See [fault-path performance validation](../docs/performance/faults.md) for the
controlled LMbench comparison, remaining gaps and correctness evidence.
See [yield optimization and validation](../docs/performance/yield.md) for FPU/rseq
changes, UP/SMP attribution and the distinct measurement profiles. MPK and
automatic glibc rseq registration remain enabled. Test entry points are grouped
under [tests](tests/README.md); [maintained documentation](../docs/README.md)
replaces the old experiment journals in the test tree.

`make check` and the R3 build script verify `patches/linux/restored.sha256`:
23 named generic bases have been restored byte-for-byte to Linux v6.6,
including upstream whitespace. The checksum checker verifies the virtual base
for a file covered by a maintained patch, preserving its pin while the build
transaction is applied. They cover procfs, standard init console setup,
the page allocator/GFP flags, task stacks, per-CPU setup, filesystem I/O,
retired runtime fields and IRQ-yield hooks, and eventpoll; provenance
and limits are listed in `gflux-r3/GFLUX_BASELINE.md`. These checks do not cover
the entire imported Linux delta. The obsolete NOMMU host-smaps proxy and
uncalled projection hooks are removed. `GFLUX_FORK_STATS`, whose old projection
phases no longer had callers, is retired; native path measurements continue
to use `GFLUX_PATH_STATS` below.

Both checks also validate all maintained patches in `patches/linux/series`.
The committed Linux tree contains the unpatched source for these files. `make
check`, `make check-r3-abi`, and the R3 build script apply the ordered series
for their work and restore the source afterward. Keep generic Linux changes in
the patch files so a clean checkout starts from one consistent base state.
The Linux 6.6 compatibility target accepts failures that the unmodified 6.6
kernel also has. The later generic backports `0005`–`0010` and `0012` remain
as provenance files but are excluded from the default series; they must not be
applied solely to turn those LTP results green. Patch `0011` stays in the
series for the configuration with transparent huge pages disabled and does not
change the default THP-enabled runtime path.
Patch `0014` connects ordinary Linux page migration to gFlux's execution-page
admission. Compaction otherwise turns a previously admitted anonymous code
page into XOL execution after its PFN changes, causing severe overhead in
`hugefork02`. The architecture preserves a per-PTE token only for ordinary
private read-only executable anonymous pages. Restoration requires the original
migration PFN, both locked base folios, matching destination PFN and identical
page bytes; every mapping still passes the normal page-table and physical-range
checks. Failed migration can restore the original folio. Unsupported mappings
retain normal admission. This hook preserves Linux compaction rather than
disabling it or changing LTP's timeout.
On ar200ca, the MPK-enabled repair passed all 10 smoke commands, eight original
`hugefork02` repeats (3.797–5.356 seconds including VM startup), and five related
memory regressions. An isolated logging image confirmed an actual code-page
migration retaining direct execution. `make check` and MPK-off/on R3 builds
passed. These targeted checks do not replace the prior full-run results or
constitute an independent stock Linux 6.6 performance measurement.
The native `arch/gflux/configs/defconfig` expands to the supported features
enabled by the Flux AE LTP config at commit `4d7a5a7e`, plus gFlux-specific
options. It keeps `CONFIG_GFLUX_MPK=y` and Flux's four 1 GiB RAM disks.
The R3 image build still selects the required OCI device and console options;
LTP fixtures supply guest device nodes and module indexes separately.
The scheduler hook defaults to upstream cache-local wake-list behavior;
gFlux selects direct activation within one LLC while retaining cross-cache
offload and all existing scheduler synchronization. It does not change R0 ABI.

## Flux glibc

The runtime libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned
to `4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8`, the same revision as the
original Flux repository. Its modified syscall gates at `0x100000` and
`0x100008` are part of the runtime ABI; do not replace it with stock glibc.

```sh
git submodule update --init third-party/glibc
make build-libc-init
GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs" make build-r3-image
```

The dependency is built out of tree in `build/glibc` and installed into
`build/glibc-install`, without modifying its source or the host libc.
`GFLUX_BUILD_JOBS` controls parallelism. These binaries are guest-only;
do not run them or their dynamic loader directly on the host. Cross-build
mode also prevents install-time execution of the patched `ldconfig`.

`scripts/build-libc-init.sh` defaults to the patched libc and links its CRT
and static archive explicitly. `GFLUX_LIBC_KIND=musl` or `system` selects
supplementary compatibility fixtures, not the formal Flux runtime baseline.
Use `GFLUX_LIBC_ROOTFS` to keep those fixtures in separate output directories.
The default `make build-r3-image` payload remains the small raw-syscall
bring-up fixture; use the explicit initramfs above for Flux glibc testing.

## Native local-return regression

Use a dedicated R3 image configuration with `CONFIG_GFLUX_MPK=y` and
`CONFIG_GFLUX_SELFTEST=y`. The raw fixture additionally tests a rejected IRET,
single-stepping across a cold page fault, DF/CF restoration, and writes to a
present read-only Shared return frame.

```sh
GFLUX_R3_IMAGE_OUTPUT="$PWD/build/r3-mpk-image" make build-r3-image
GFLUX_R3_ELF="$PWD/build/r3-mpk-image/gflux.elf" make build-r0
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_CPUS=2 \
  GFLUX_ACCEL=kvm GFLUX_HOST_CPUS=2,3 GFLUX_RUN_TIMEOUT=30s \
  GFLUX_EXPECT_R3_MPK=1 tests/integration/smoke-r0.sh
```

For the formal libc run, build with `GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs"`
and add `GFLUX_EXPECT_R3_LIBC=1` to the smoke command. For unpinned emulation,
use `GFLUX_ACCEL=tcg` and omit `GFLUX_HOST_CPUS`.

`gflux local PF path passed` reports 64 cold anonymous page faults originating
in Flux context in real R3 Linux. Each fault is sampled separately; counter
snapshot gates are outside the timed interval. Fast samples have no additional
R0 syscall, notification poll/delivery, or TLB IPI. Samples with scheduling or
notification work retain their counters and are reported separately as slow.
Times are raw TSC ticks, including fault entry, Linux MM allocation, state
save/restore and local return—not isolated IRET cost or an App-fault benchmark.
The retired context-resume opcode is rejected and counted if accidentally used.

The selftest also injects one exception after lowering PKRU in each new task's
return tail, then nests a real R0 poll/UINTR delivery before resuming it. This
probe is compiled out without `CONFIG_GFLUX_SELFTEST`; its injection marker is
accepted only together with successful application regressions.

## Application path measurements

Enable `CONFIG_GFLUX_PATH_STATS=y` in the OCI image's R3 configuration before
`make build-oci-image`. This adds a read-only `/proc/gflux_path_stats` snapshot
ioctl for the calling Linux CPU, using the existing R0 observation syscall.
The ioctl returns 16 counters, including notification-send and notification-return
counts. `syscalls` counts the common R0 SYSCALL dispatcher, including notification
sends; asynchronous interrupts and notification polls are separate. The application
pins itself before sampling. Each snapshot adds one counted
syscall; the fixture subtracts the after-snapshot syscall from each delta and
keeps both snapshot ioctls outside the TSC interval. This is a diagnostic image,
not an instrumentation-free measurement.

With an existing `build/oci-bash-bundle/rootfs` (including `/bin` and `/work`):

```sh
cc -O2 -Wall -Wextra -Werror tests/apps/native-path-bench.c \
  -o build/oci-bash-bundle/rootfs/bin/native-path-bench
mkdir -p build/oci-native-bench
cp tests/apps/native-path-config.json build/oci-native-bench/config.json
```

On the test host, set the following paths to the copied artifacts and run:

```sh
GFLUX_ENV=/path/to/gflux-env GFLUX_IMAGE=/path/to/gflux-oci.iso \
GFLUX_BUNDLE=/path/to/oci-native-bench \
GFLUX_HOST_BENCH=/path/to/oci-bash-bundle/rootfs/bin/native-path-bench \
GFLUX_VIRTIOFSD=/path/to/virtiofsd \
GFLUX_HOST_CPUS=2,3,4,5 GFLUX_BENCH_HOST_CPU=3 GFLUX_BACKEND_CPU=0 \
  bash tests/bench/bench-native-path.sh
```

The host binary must use the host toolchain/runtime, never Flux libc on the
host. Native OCI exec normally uses the embedded Flux runtime. For a matched
runtime control, copy the original host loader/libc into a separate guest
directory and invoke that loader explicitly in the bundle; set
`GFLUX_HOST_RUNTIME` to the same host-side directory. This avoids OCI's Flux
runtime bind mounts without relinking the benchmark. The harness runs five
serial pairs by default, alternating order, with a fresh VM for each native
run. It saves full per-run logs, summary lines, CPU/host metadata and artifact
hashes in a new directory. It requires noninteractive sudo for native launch.
Host Linux is a reference floor, **not the original Flux differential baseline**.
No kernel modules are built or loaded by this harness. Set
`GFLUX_BENCH_FREQ_KHZ=2000000` to require min=max=2 GHz on the experiment CPUs
before every run; the harness records but never changes host frequency policy.
`GFLUX_BENCH_REQUIRE_STATS=0` allows a PATH_STATS-disabled image and a bundle
without `require-stats`. This removes observer ioctls, not R0's permanent
per-CPU counters. Preserve `TMPDIR` under the chosen home-based run directory.

Each run measures 4,096 first writes to cold anonymous 4 KiB pages with a warmed
leaf table, 4,096 warm writes, and 16 `mprotect`/unmap lifecycles. Native samples
require exactly one page fault for each first write. Hardware fault frames
normally carry RF; its exact restoration may use an R0 context-resume gate,
which is recorded rather than rejected or silently removed.
Results are raw TSC ticks (fenced RDTSC overhead included), not core cycles or
isolated IRET latency. They include Linux allocation and native exception handling.
`quiet-window` allows these context-resume syscalls but no unrelated syscall,
MM fence/switch, notification-send/return gate, notification, poll, TLB IPI or
non-PF exception. All samples, including eventful windows and maxima, are retained in
the summaries. Counter windows include syscall tails outside the TSC interval;
an eventful window does **not** measure isolated notification latency. The
single-thread MM operations do not establish remote-shootdown performance.

For MM lock scaling use `tests/bench/bench-mm-locks.py` with `--env`, `--image`,
`--rootfs`, and `--virtiofsd`, on the experiment host as root. Compile
`tests/apps/native-mm-lock-bench.c` with `cc -O2 -Wall -Wextra -Werror -pthread`
into that rootfs. It compares 1/2/3 pinned shared-mm threads and independent-mm
processes using the original loader/libc in `/native-runtime`. `--fillers`
occupies unused worker CPUs with independent-mm helpers, preventing idle-mm
borrowing from changing the shootdown target set; these extra cores are reported.

Use a separate `CONFIG_GFLUX_MM_PROBE=y` image and `--probe --fillers` for phase
attribution. The benchmark enables `/proc/gflux_mm_probe` only after setup,
then disables it after all workers complete, before teardown/reporting.
Counters are cumulative, with no live reset. R3 body, lock-wait/held and R0
fence-roundtrip spans overlap and include probe overhead: they are not additive
exclusive CPU profiles. Normal timing images must leave this option off.
See [MM results and attribution](../docs/validation-history.md).

The fork fixture additionally accepts `GFLUX_FORK_MM_PROBE=1` in a separate
`CONFIG_GFLUX_MM_PROBE=y` image. It reports mm-copy, admission, registration,
rewrite-copy and return-storage phases; `MM_FORK` distributions contain only
the first 128 samples per phase/CPU. Individual admission timings require the
additional `CONFIG_GFLUX_MM_PROBE_PTE=y`; leave it off for coarse fork phase
attribution. Per-PTE probes are intrusive and must not be used for clean
latency comparisons. `GFLUX_FORK_LAYOUT=1` reports smaps
before timing. `GFLUX_FORK_ANON_PAGES=N` optionally adds up to 4096 populated,
read-only anonymous base pages before timing to diagnose the page-copy slope;
it changes the workload and must be reported, not silently added to a baseline.
See [fork performance and lifetime results](../docs/validation-history.md).
The primary fork result now uses the unmodified Flux AE `fork 1 2000` benchmark
and reports means; see [AE timing contract](../docs/validation-history.md).
[Return-storage results](../docs/validation-history.md) cover direct header
page insertion, eight private inline operand slots, overflow and safe retirement.

Application syscall dispatch is a Kconfig choice (default **B**, unchanged):

- **A — `CONFIG_GFLUX_NATIVE_SYSCALLS=y`:** preserve native application
  `syscall` instructions, including JIT code, and delegate through R0 to R3's
  Linux dispatcher. No syscall/red-zone rewrite. With MPK, scan every newly
  admitted execution snapshot; decode/patch only when sensitive bytes occur.
- **B — `CONFIG_GFLUX_ZPOLINE_SYSCALLS=y`:** rewrite syscall/red-zone sites
  into the existing R3 call gates. Native R0 delegation remains available as
  a fallback. MPK admission still applies independently.

This affects executable mappings, including the ELF interpreter and shared
libraries, not all process memory. Scanning a range does not imply patching
every instruction. Both modes currently retain private snapshot preparation;
A alone does **not** make ordinary executable mappings refaultable shared
backing or eliminate fork PTE copying. Newly generated/modified executable
code must be admitted again. Use `tests/integration/test-oci-syscall-dispatch.py --mode a`
or `--mode b` with `--env`, `--image`, `--rootfs`, and `--virtiofsd` to verify
actual file/JIT instruction bytes, getpid results and MPK write revalidation.
Build its `tests/apps/syscall-dispatch.c` fixture on the experiment host only.
See [A/B results and limitations](../docs/validation-history.md).
The B path also skips its separate MPK decoder pass when the original bytes
contain no sensitive pattern; final patched-byte and executable-edge checks
remain mandatory. [B rewrite analysis](../docs/validation-history.md) records
real-library patch density, anonymous-page amplification and measured limits.
The [execution-image design](../docs/architecture/execution-images.md) moves immutable backing
construction before rewrite publication. The sealed-only stage is implemented;
registered immutable-root ELF/DSO loading is also supported experimentally.

`CONFIG_GFLUX_EXEC_IMAGE` is an **off-by-default experimental** path for fresh,
private RX mmaps of fully sealed memfds or explicitly registered immutable
virtiofs roots, including fixed replacements and
subranges of merged VMAs. It uses an internal shmem
image (visible as a different file in `/proc/maps`). Analysis and patching use
private kernel storage, then publish frozen file-backed RX pages without first
creating application anonymous execution pages. Fork inherits the image and
shared records; it does not repeat byte validation or force PTE copying.
Mutable files and unregistered ELF mappings retain their existing backing path.
Rewrite records use shared immutable storage with private discard bitmaps.
Image builders also reuse local instruction-decoding plans from a bounded
cache. Each hit compares all original input bytes and copies relative patches
into private storage. Mapping records, final-byte scans and executable-neighbor
decisions are generated for each publication. Anonymous rewrite transactions
use their existing analysis path. The cache holds at most 64 entries with a
32 MiB content/plan budget; allocation failure uses the normal decoder.

On ar200ca, eight paired `hugefork02` runs with the same ELF, four Linux
workers and the same QEMU memfd backend measured median guest command times
of 51.029 ms for gFlux and 44.543 ms for unmodified Linux 6.6 (ratio 1.146).
The stock `mem=3G` argument capped physical addresses and produced about
1.87 GiB MemTotal on Q35; gFlux has a 3 GiB R3 lease. These measurements need
a corrected usable-RAM control before they establish equal-RAM overhead.
Before this cache, gFlux measured 134.804 ms against
43.099 ms in a separate eight-pair cohort. Both measurements include command
launch and LTP setup and exclude VM startup. The stock guest uses standard
glibc and an initramfs; gFlux uses its Flux runtime and virtiofs root. This
single workload does not establish overall benchmark parity. Cache helper
tests, `make check`, MPK-off/on builds, ten smoke commands, five memory
regressions and seven execution-image cases passed.

Build `tests/apps/exec-image.c` on the test host and use `tests/integration/test-oci-exec-image.py`
with the usual env/image/rootfs/virtiofsd arguments; `--expected-image 0` checks
fallback, and `--case bench --pages 512 --child-pages 1 --cpus 2` reports both
parent return and child execution/exit/wait costs. `--case fail-nth` requires
the explicit guest fault-injection profile. The basic case checks zero anonymous
image pages and absent child execution PTEs before the first access. See
[execution-image behavior](../docs/architecture/execution-images.md) and
[historical validation](../docs/validation-history.md).

To opt an OCI bundle into the file-backed path, use `root.readonly: true` and
`"annotations": {"org.gflux.exec-image": "immutable-root"}`. This is an explicit
promise that the host tree will not be modified in place during the VM's
lifetime, not just a guest permission setting. Env exports it read-only with
immutable caching; OCI init registers that exact mount with R3. An ordinary
read-only mount is not enough. Mutable/nested exports are not implicitly
registered, and writable application directories should be separate mounts.

This mode preserves the root's **preinstalled runtime**, instead of overlaying
the bootstrap runtime. Install the project's patched Flux glibc/loader into
the experimental root before publication; do not silently substitute host
glibc. Existing unannotated OCI bundles keep the Flux runtime overlay behavior.
Use `tests/integration/test-oci-exec-image.py --immutable-root --runtime /gflux-runtime
--case libc --case export-policy` with a root containing those exact artifacts.
`tests/integration/test-oci-immutable-fork.py` compares the original Flux AE fork executable
under the same patched runtime with registration off/on. Both sides select
`"org.gflux.hostfs.root-cache": "immutable"` to match host caching; that cache
annotation alone does not register execution images. Build all artifacts
on the experiment host before timing; never execute Flux glibc on the host.

Source-file identity still changes in `/proc/maps`. Private writes remain COW;
returning to the source restores its filesystem fault operations as well as
the file reference. B skips its decoder when no syscall/gate transform is
possible, while retaining MPK and executable-neighbor checks. The patched
libc's single-page write/refault case now passes (`--case libc-page`); ordinary
split instructions and forbidden split bytes are covered by `--case boundaries`.
Ranges containing candidates first use strict decoding. Undecodable mixed
code/data may fall back to original bytes/native syscalls, with sensitive pages
kept NX and checked through XOL; Flux sigreturn-gate candidates are excluded
from that fallback. This does not promise support for every XOL instruction.

For the two-worker measurement, compile `tests/apps/native-smp-bench.c`
with the same flags plus `-pthread` to `rootfs/bin/native-smp-bench`, and copy
`tests/apps/native-smp-config.json` to `build/oci-native-smp-bench/config.json`.
Run the same harness with `GFLUX_BENCH_SUITE=smp`, that bundle path and host
binary path. It pairs guest Linux CPUs 0/1 with host CPUs 3/4 under the above
configuration. Each run excludes one initial RO/RW pair and one initial signal,
then records 64 RO + 64 RW `mprotect` calls and 256 `pthread_kill` roundtrips.
The receiving application thread spins, keeping the shared mm active, and
publishes completion only after the signal handler returns to ordinary code.
The signal timing includes the send gate, target notification/handler/return
and shared-memory acknowledgement, not a pure hardware IPI measurement.
Both workers snapshot their own counters outside the sender's TSC interval;
the two windows differ and can also include timer/scheduler work. Send gates,
receiver TLB/notification IPIs, syscalls, polls and flushes are reported
separately. No subtraction of unrelated single-thread medians is used to
claim an isolated shootdown cost. The fixture also checks v1 ioctl compatibility
and rejects unknown commands/invalid pointers before measured samples.

## OCI hostfs cache contracts

OCI bind exports default to `mutable` (`virtiofsd --cache never`): host changes
are permitted, but shared mmap is not promised. For a guest-owned data tree,
opt in through this annotation on an otherwise ordinary bundle config:

```json
{
  "annotations": {
    "org.gflux.hostfs.bind-cache": "[{\"destination\":\"/scratch\",\"cache\":\"exclusive\"}]"
  }
}
```

Each entry must identify one unique bind-mount destination. `exclusive` uses
`cache auto`; the caller must prevent host/other-VM writers for the export's
entire lifetime. `immutable` uses `cache always`, requires a `ro` mount and a
publication never modified in place while exported. These are explicit caller
contracts, not enforced host inode locks. Neither mode enables writeback or
`allow-mmap`. Backend namespace/seccomp isolation and backend/guest read-only
enforcement remain enabled. The dedicated OCI root keeps its existing exclusive
contract; the annotation only selects bind policies.

Cached sources may not overlap other exported trees, except when both exports
are immutable and read-only. Canonical paths catch symlink aliases; callers
must also exclude hard-link aliases and external writers. Invalid, duplicate,
missing-target, non-bind or immutable-writable selections fail before launch.

Compile `tests/apps/hostfs-cache.c` with
`cc -O2 -Wall -Wextra -Werror` into the dedicated bundle, then run it with
`mutable` or `exclusive` as argv[1] and a fresh host directory bound at `/tmp`.
The former must reject shared mmap; the latter checks shared views, fork,
msync/fsync, truncate/SIGBUS, extension and rename/link/unlink. After the VM
exits, inspect `result.bin` (8192 bytes, `X` at offset 0, `Z` at 4096, zeros
after 4096), then use that stable tree read-only with `immutable` to verify
shared reads and denied writes. Readback is not a crash-durability test.

## Native LTP regression

### Syscall-work probes

`tests/apps/syscall-work.c` checks application-installed seccomp ERRNO (also
across fork/exec), TRAP with complete SIGSYS metadata, KILL_PROCESS,
cross-CPU pthread TSYNC, all six 64-bit filter arguments, ptrace entry/exit
notifications, and signal-driven syscall restart. It exercises both Flux libc's
call gate and rewritten raw syscall instructions. Compile with
`cc -O2 -Wall -Wextra -Werror -pthread` into the
dedicated rootfs as `/bin/syscall-work`, then run on the test host:

```sh
sudo -n python3 tests/integration/test-oci-syscall-work.py --env /path/to/gflux-env \
  --image /path/to/gflux-oci.iso --rootfs /path/to/dedicated-rootfs \
  --virtiofsd /path/to/virtiofsd \
  --case seccomp-errno --case seccomp-trap --case seccomp-kill --case seccomp-tsync \
  --case seccomp-args \
  --case trace-events-libc --case trace-events-raw \
  --case restart-libc --case restart-raw \
  --case seccomp-restart-libc --case seccomp-restart-raw \
  --case restart-block-libc --case restart-block-raw
```

Without `--case`, the tool additionally probes register-oriented tracing and
SYSEMU, including six 64-bit arguments, GETREGS/NT_PRSTATUS equivalence,
partial SETREGSET, and write/readback equivalence. The architecture now supplies
the general-register view and the previously commented generic SYSEMU work
logic is restored directly (not maintained as a new Linux patch). The corrected
implementation passes all 17 guest cases on ne5260m7-5418y, including the four
previously failing register/SYSEMU probes; see
[current validation status](../docs/validation-history.md).
This does not advertise complete x86 ptrace support: debug registers,
single-step, FP/XSTATE regsets and application GS ownership are not implemented.
CALL-gate registers retain their C ABI; GET_SYSCALL_INFO separately decodes the
six Linux arguments. It also does not add OCI seccomp configuration parsing. Generic seccomp
dispatch is restored directly to the upstream Linux logic; arch owns the
saved register metadata and the return-work decision.

The restart probes require a blocked pipe read to survive `SA_RESTART`, and
use stop/continue plus a filter on `restart_syscall` to verify restart-block
dispatch. Stop/continue runs in a child because the OCI entry process is PID 1.
The architecture keeps the original CALL/raw register view for signal return;
its argument accessor decodes a private entry-ABI flag for generic syscall work.

### Fork/rewrite concurrency probes

`tests/apps/fork-rewrite.c` checks fork, clone, clone3, vfork, non-CLONE_VM
vfork variants, and concurrent RX republishing on a second Linux CPU. Each
child executes inherited rewritten code, restores its original bytes with
mprotect, republishes it, and checks its own PID. The concurrent case also
exercises COW on adjacent TLS while temporary RW VMAs merge and split.
The RWX cases cover first-write/refault, parent/child COW, writable GUP through
`/proc/self/mem`, and rejection of both forced writes to direct RX and execution
of injected WRPKRU. RWX backing remains hardware NX and executes via validated
XOL snapshots. The kernel selftest also checks NX after writable GUP and rejects
direct RX publication while an external writable reference is retained.

Build the fixture with `cc -O2 -Wall -Wextra -Werror -pthread` and install it
as `/bin/fork-rewrite` only in the dedicated guest rootfs. For the full suite,
merge `tests/configs/fork-fail.fragment` into a dedicated native test image:

```sh
sudo -n python3 tests/integration/test-oci-fork-rewrite.py --env /path/to/gflux-env \
  --image /path/to/fault-injection-test.iso --rootfs /path/to/dedicated-rootfs \
  --virtiofsd /path/to/virtiofsd
```

`uffd` and `uffd-fail-nth` require USERFAULTFD (included in the fragment).
Their event reader republishes executable memory **before** reading the fork
event, exercising the transaction-lock/event-wait boundary. The injected case
requires failed forks that actually queued and completed events, not just
early allocation failures. The generic begin/end hooks are maintained in
`patches/linux/0003-mm-fork-snapshot-hooks.patch`; their R3 implementation does
not change the R0 ABI.

The `zombies` case retains 96 exited children with waitid(WNOWAIT) before
reaping, checking that dead tasks no longer pin R0 root slots until task RCU
destruction. It exceeds the root-table capacity without increasing that capacity.

For real-library rewrite admission, compile `tests/apps/rewrite-libraries.c`
with `cc -O2 -Wall -Wextra -Werror`. Place the ELF libraries listed in
`tests/apps/rewrite-libraries-config.json` in a dedicated rootfs's `/corpus`,
record their SHA256s, and run that OCI bundle with MPK on. This fixture maps,
withdraws and republishes each executable PT_LOAD segment; it does not execute
optional ISA or claim library API compatibility. Kernel decoder tests also
cover nine CET/SIMD/crypto/BMI/addressing forms plus the 64 FMA4 combinations.
Run `tests/integration/test-oci-rewrite-libraries.py` with the same four path arguments as
the fork harness to report every corpus member independently. All seven corpus
members pass with the mixed-code/data fallback, including libcrypto's inline
AES tables. `tests/apps/crypto-compat.c` additionally tests real SHA/AES/EC APIs
under the patched Flux libc (`--case crypto` / `--case crypto-soft` in the image
harness). See [validation and pending final rechecks](../docs/validation-history.md)
for the selective-NX policy, byte offsets, hashes and the current SSH blocker.

`fail-nth` arms only the guest fixture's `/proc/self/fail-nth`, with global
failslab probability zero. It verifies recovery after 192 successive allocation
positions; boot logs retain the injected-failure stacks. A native stats ioctl
and tmpfs `/dev` check precede debugfs configuration, guarding against accidental
host execution. Do not use this instrumented image for performance comparisons.
Individual cases may be selected with `--case`; `fail-nth` requires the fragment.
These tests do not cover userfaultfd fork-event notification or establish that
the generic fork/rewrite synchronization can be removed.

### LTP manifest

`tests/integration/run-ltp-native.py` runs each manifest row in a fresh OCI VM, never on
the host. Use the original Flux LTP 20260130 installation read-only. The initial
25-case manifest covers process/MM, signal/futex and filesystem calls; it is
not the complete LTP suite. The separate stress manifest runs the unchanged
`getpid01 -i 10` three times (1,000 fork/wait checks per fresh VM).

Prepare a dedicated bash rootfs with `/proc`, `/dev`, `/tmp`, `/ltp`, `/bin/sh`
pointing to bash, and `cp` plus its non-libc dynamic dependencies. Minimal
`passwd`, `group` and `nsswitch.conf` fixtures are in `tests/apps/ltp-rootfs`;
copy them to that test rootfs's `/etc`, not over a user's existing account files.
The guest still uses the embedded Flux libc, not the host libc. On the test host:

```sh
python3 tests/integration/run-ltp-native.py \
  --env /path/to/gflux-env --image /path/to/gflux-oci.iso \
  --rootfs /path/to/dedicated-rootfs --ltp /path/to/install-20260130 \
  --virtiofsd /path/to/virtiofsd --tests tests/apps/ltp-native-smoke.tsv
```

The default pinning is host CPUs 2,3,4,5, backend CPU 0. Artifacts, test ELF
hashes, generated configs, full logs and per-case status/subtest counts are
saved in a new directory. Unknown legacy subtest counts stay `unknown`.
Nonzero exit codes remain failures even if the test printed passing assertions;
SKIP/WARN and partial coverage are not promoted to PASS. A shell parent is
required because LTP's heartbeat interprets `getppid()==1` as a dead supervisor.
This matches the original runner's process shape without changing LTP binaries.

By default `/tmp` is a 64 MiB guest tmpfs. `--disk-tmp` instead creates and exports
a new per-case writable scratch directory; the LTP installation stays read-only.
These are distinct backing configurations, not interchangeable results. Current
OCI mutable bind exports reject shared mmap under the upstream FUSE direct-I/O
policy. `--disk-tmp --disk-cache exclusive` explicitly selects cached mmap for
the harness's fresh, per-case scratch tree; no host writer is allowed until
that VM exits. The selected policy is recorded in metadata and the generated
OCI config. Device-based cases also require real guest loop devices and mkfs tools.

For those cases, compile `tests/apps/ltp-devices.c`
with `cc -O2 -Wall -Wextra -Werror` into the dedicated rootfs as
`/bin/ltp-devices`. Use a native image with `GFLUX_PATH_STATS=y`, the built-in
loop driver and its default `max_part=0`. The helper first verifies the native
stats ioctl and a private tmpfs `/dev`, then creates only the guest loop-control,
selected free loop, FUSE and Btrfs-control nodes. It `exec`s the original LTP
argv under the existing shell parent; it does not attach or format host devices.
Never execute this helper or a Flux-linked binary on the host.

Populate that rootfs's `/bin` with the host-packaged `mke2fs`, `mkfs.ext2`,
`mkfs.ext3`, `mkfs.ext4`, `mkfs.xfs`, `mkfs.btrfs`, `mkfs.vfat`, `mkfs.ntfs`,
and `mount.ntfs` (the ntfs-3g executable). Copy their matching **non-glibc**
shared-library dependencies to the rootfs and `mke2fs.conf` into its `/etc`.
Do not replace the embedded Flux libc/loader. Use `/etc/mtab` as a symlink to
`/proc/self/mounts` inside the guest. Install only into a dedicated test rootfs,
not over an existing user's tools or configuration. The harness records the
setup helper, mkfs/mount binaries, support-library/config hashes and mtab link.

With these prerequisites, add
`--memory 1G --disk-tmp --disk-cache exclusive --guest-fs-devices` to the
command above. LTP allocates its original 300 MiB per-case test device; the
larger RAM budget accommodates guest caches. The test's ELF, argv, internal
timeout and filesystem selection remain unchanged. Current coverage is ext2,
ext3, ext4, XFS, Btrfs, VFAT, NTFS via guest ntfs-3g, and tmpfs—not every
filesystem or the entire LTP suite. NTFS's guest FUSE fallback does not replace
the virtio-fs host export transport. Tool diagnostics remain in the raw logs.

R0 leases page-aligned, contiguous low RAM above the 128 MiB image arena,
using Multiboot's first-hole-bounded capacity. `--memory 512M`, for example,
provides approximately 384 MiB to R3 before its PT reserve and Linux overhead;
it no longer leaves the Linux allocator fixed at 64 MiB. RAM above the first
hole or the 3 GiB PCI aperture is not leased by this bootstrap. The separate
64 MiB tmpfs quota does not grow with RAM. Do not hide OOM, missing test
prerequisites or filesystem failures by dropping affected cases.

Build `tests/apps/native-ram.c` with `cc -O2 -Wall -Wextra -Werror` and
run it in an ordinary OCI bundle with `--memory 512M` or larger. It requires
at least 256 MiB reported by `sysinfo`, touches 160 MiB of private pages,
checks their contents across fork, and verifies sparse child COW leaves the
parent unchanged. This is an allocation/lifecycle regression, not a bandwidth
benchmark or proof that every provisioned QEMU byte is usable application RAM.

`tests/apps/native-mm-capacity.c` (same compiler flags, ordinary OCI
bundle, 256 MiB VM) fills the current R0 root-capability budget with live,
pipe-blocked children. Repeated admission must fail while they remain alive;
after releasing and reaping them, four times that many serial fork/wait calls
must succeed. It also checks private COW contents. Root admission can drain
already-retired task tails through RCU and a dedicated reclaim-safe workqueue
before retrying once; it never retires a live root to manufacture capacity.
This slow path is distinct from normal local page-fault return and does not
raise the finite concurrent-root limit.

For a focused XOL regression, build `tests/apps/native-xol-branch.c` with
`cc -O2 -Wall -Wextra -Werror`, then run it via the ordinary OCI launcher. Its
shared executable mappings force checked XOL for NOTRACK register/RIP-relative
CALL/JMP. WRPKRU, far branches and invalid LOCK combinations must still receive SIGILL.
It also makes 200 single-stepped calls to the public Flux syscall gate; those
completions must be handled as App XOL work before the gate's first instruction.
`native-xol-xstate.c` additionally checks FXSAVE/XSAVE/XSAVEOPT/XSAVEC roundtrips,
MXCSR, disabled PKRU restoration, malformed restore images and protected-memory
faults. `native-xol-ops.c` (compile with `-pthread`) checks VEX map handling using
AVX2/FMA values, YMM upper-half clearing, RIP-relative operands, and two pinned
threads performing 4,000 atomic increments through shared-code XOL. These are
guest-only, fixed-target tests; unsupported CPU features fail explicitly.
`native-xol-boundary.c` covers instructions whose first bytes are on certified
RX pages while later bytes require XOL, including a second file page refaulted
after truncation. It verifies completion without loosening NX, rejection of a
non-executable continuation, and rejection of WRPKRU assembled across pages.

## Flux Domain trust contract

R0 and the MPK-protected R3 Flux Linux kernel are one trusted computing base;
App is untrusted. CPL3 alone does not identify App authority. R0 authenticates
the saved execution domain before dispatching privileged syscalls. R3 must use
uaccess for App pointers and pass only live, kernel-owned buffers to R0.

Trusted R3 constructs native page tables and keeps kernel mappings present in
all roots. Production R0 does not rescan a new PGD template or software-walk
every kernel-buffer copy. These construction checks remain available with
`GFLUX_R0_FEATURES=trusted-checks` (also in Rust debug builds). R3's internal
PT ownership/address assertions and empty-directory scans run with
`CONFIG_GFLUX_SELFTEST` or `CONFIG_DEBUG_VM`; App mapping policy is not gated.

Kernel-buffer APIs carry an explicit unsafe lifetime contract: the caller or
registration owner must keep the complete buffer mapped and appropriately
readable/writable through the synchronous operation. Registered exception,
notification and return records use permanent per-CPU storage or the stopped
task's pinned stack. A diagnostic page-table walk is not a lifetime pin.

The following are **not** redundant trusted-construction checks: App PKRU and
gate authentication; user-pointer and executable-byte admission; async return
task/root matching and prevention of privilege upgrades; hardware-valid return
addresses/flags; allocation errors; capability generation and live references;
TLB acknowledgements and RCU retirement; bounds on device and CPU resources.
They remain enforced. MPK-off retains its existing explicit lack of domain
filtering; this trust contract does not turn that mode into App isolation.

Review classification for future changes:

| Path | Trusted internal work | Production checks retained |
| --- | --- | --- |
| R0 MM root creation | PGD content/template scan is diagnostic-only | Root arena/alignment, duplicate roots, capability ownership/generation and active references |
| R0 exception delivery | Registered-layout reuse, direct kernel copies; repeated handler/stack mapping walks are diagnostic-only | Dynamic stack bounds, including App RSP and nested-stack exhaustion |
| R0 explicit context resume | R3 record consistency is diagnostic-only | Hardware-valid return handling and PKRU restoration policy |
| R0 asynchronous return assist | One record snapshot, no duplicate validity pass | Current task/root and entered-domain matching; no App privilege upgrade |
| R0 console/counter buffers | Direct access after Flux-domain authentication | Fixed transfer-size limits and synchronous buffer ownership |
| R3 PT pool | Slot identity assertions and empty-directory content scan are diagnostic-only | Allocation failure, live-link/free constraints and TLB/RCU ordering |
| R3 mapping/rewrite/uaccess | No change to App admission | Protected-range/PFN policy, executable-byte safety, private-write/COW and reader lifetime |
| R3 TLS input | Validate at clone/arch_prctl/ptrace entry, not at each R0 restore | App TLS range before publishing it to the scheduler |
| Boot, CPU, timer and device registration | Cold setup is not the fork hot path | ABI shape/alignment, hardware capabilities, resource bounds and permanent-registration lifetime |

## Local App page-fault return

Local return is the default ordinary App data-PF path, with no separate
Kconfig or Cargo feature. R0 samples DR7 during CPU initialization and grants
a context flag only with all breakpoint enable bits clear. The current kernel
has no runtime DR writer/hardware-breakpoint API; adding one requires revoking
this permission first. External changes to guest debug registers after
initialization are not supported by this policy. There is no per-PF MOV DR
or additional resume syscall.

R3 accepts only ordinary App data faults, excluding TF, ptrace, XOL, PKRU and
reserved-bit faults. A CPU-local nesting sequence, context-switch counts and a
sticky user-exit-work flag reject scheduling, nested handlers and signal/work
processing. The original snapshot remains intact. Only in this eligible case
does R3 normalize the scratch return RF bit and use the existing committed
local-return protocol, including pending notifications and recovery windows.
Other cases keep the full return path because their architectural or lifetime
requirements differ, not as an alternative compatibility implementation.

Base-page permission upgrades now follow native x86 `ptep_set_access_flags`
and its no-op `flush_tlb_fix_spurious_fault`. This removes an unnecessary R0
invalidation for same-PFN reuse. It does not remove `ptep_clear_flush` when COW
changes the PFN, downgrade invalidations, remote shootdowns or table retirement.
Consequently ordinary base-page reuse can have just one R0 PF entry; a real
PFN-copy COW still has its separate R0 invalidation gate.

The dedicated PT reserve also remembers pages returned empty after TLB/RCU
retirement. Fresh pages are cleared; known-empty recycled pages need no second
whole-page clear. Roots scrub borrowed template slots before entering this
pool. Allocation/free content assertions, including leaves, remain enabled in
SELFTEST/DEBUG_VM. The clean bit uses padding in the existing 32-byte slot.

THP splitting uses temporary stack PMDs as well as real table entries. The
populate helper constructs temporary values without registering hardware links;
publication into the PT reserve retains normal link accounting. Run
`python3 tests/integration/test-oci-pt-recycle.py --env PATH --image PATH --rootfs PATH
--virtiofsd PATH` as root on the VM test host (rootfs must contain
`/bin/pt-recycle` and the patched runtime at `/gflux-runtime`, or use `--runtime`).
It exercises collapse, fork/COW, split and unmap with one and three Linux CPUs.

See [return-storage-results.md](../docs/validation-history.md) for the
direct COW benchmark, counter proof, fork comparisons and validation limits.

For COW attribution, `tests/integration/test-oci-cow.py --mm-probe` uses the diagnostic
`cow-path-mm-probe` fixture and an MM-probe image; `--diagnostic` instead uses
path counters. Neither is a timing result. Stock Linux/KVM comparisons reuse
`tests/bench/build-linux-fork-control.py --cow-benchmark PATH` and
`tests/bench/test-fork-platforms.py --workload cow-copy` (or `cow-reuse`).

## Native PCID regression

The same MPK-enabled images exercise an eight-slot, worker-local PCID cache.
Its key includes the instance, generation-bearing address-space handle, root
PFN, and observed TLB generation. Reusing a tag or reactivating an invalidated
inactive mm flushes that tag before execution. Shared-kernel fences currently
invalidate all local tags on every online worker; private-mm fences target
active workers and leave inactive workers to check the generation on bind.
Range-selective invalidation is not implemented yet. The hardware rules are
Intel SDM Vol. 3A sections 5.10.1 and 5.10.4 (CR3 no-flush, INVPCID, and PGE).

`gflux native PCID test passed` measures 32 roundtrips (64 real address-space
switch gates), verifies inactive-mm physical-page replacement, and exceeds
the cache capacity to exercise tag reuse. With PCID support, the warmed loop
requires 64 hits and no flushing CR3 loads; without it, the fallback requires
64 flushing loads. `roundtrip_ticks` includes both gates and an application
mapping read/check, not just the MOV CR3 instruction. Counter snapshots are
outside the timing interval; syscall and TLB IPI counts are reported explicitly.
Compare results only on the same accelerator, host CPUs and feature settings.

## Native Linux SMP regression

R0 boots every leased worker with a distinct Linux logical CPU ID. Secondary
CPUs wait without touching a Linux stack or per-CPU data until `__cpu_up`
publishes their idle task. They then bind the common native kernel root, idle
stack and GS before registering exceptions/notifications and starting RCU and
CPU-hotplug callbacks. No host pthread startup handshake remains.

With the MPK/selftest image configuration above and `CONFIG_NR_CPUS >= 3`:

```sh
scripts/build-libc-init.sh
GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs" \
  GFLUX_R3_IMAGE_OUTPUT="$PWD/build/r3-mpk-image" make build-r3-image
GFLUX_R3_ELF="$PWD/build/r3-mpk-image/gflux.elf" make build-r0
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_CPUS=4 \
  GFLUX_ACCEL=kvm GFLUX_HOST_CPUS=2,3,4,5 GFLUX_RUN_TIMEOUT=40s \
  GFLUX_EXPECT_R3_MPK=1 GFLUX_EXPECT_R3_LIBC=1 tests/integration/smoke-r0.sh
```

Four vCPUs mean one sidecar and three Linux CPUs. This fixed pinning is used
on `oslab-ar200ca-225h`; it is not a claim of exclusive host-core ownership.
Omit `GFLUX_INITRAMFS_SOURCE` and `GFLUX_EXPECT_R3_LIBC` for the raw MPK fixture.

The Linux tests check synchronous call-function delivery and task-stack/CPU
identity, plus real remote TLB invalidation while Linux notifications are
disabled. The remote CPU warms an application translation, holds that mm
active, and must read the replacement PFN after the fence. The output records
remote TLB IPI/flush counts and the full syscall-plus-shootdown `fence_ticks`.
`callback_ticks` averages complete synchronous callbacks (including local
callbacks), not bare hardware IPI latency; these are smoke samples, not a
statistical benchmark. MM reclamation explicitly drains Linux's lazy-mm
references on every CPU before checking final page-table release.

The patched-glibc fixture creates simultaneous threads on all allowed CPUs,
rotates their affinity for eight rounds, checks TLS/PKRU after migration,
faults fresh pages and changes shared-mm protections between barriers. It also
retains the 16-round pthread/futex and fork/exec regressions. Cooperative core
transfer between independent Linux instances is a separate, unfinished step.

## Native TTY regression

The console backend lives in `arch/gflux/drivers/hvc.c`, using unmodified Linux
hvc/N_TTY. R0 console transport/syscalls are separate from SMP startup. UART
receive readiness is sampled by the sidecar at roughly 1 ms intervals and
delivered through the existing software notification path. The raw TTY output
gate does not repeat Linux's CR/LF processing. Non-terminal OCI bundles use
three named virtio-console ports (`gflux.stdin`, `gflux.stdout`,
`gflux.stderr`) and keep the debug UART separate. Bounded little-endian frames,
explicit EOF and output acknowledgements preserve stream ordering and drain
output before the supervisor accepts the published exit result. Host signals
are sent on the stdout port to the guest process group.

HVC registers its console using the standard early-discovery hook, so Linux's
unmodified `console_on_rootfs()` opens `/dev/console` for PID1. The image builder
prepends the upstream default cpio device list when a source directory lacks
that node; no host device node is created and the supplied tree is untouched.
Explicit cpio archives/file lists must provide `/dev/console` themselves. Init
programs establish their own sessions/controlling terminals, as on ordinary
Linux. Early printk hands off from the R0 boot console to HVC, without forcing
`keep_bootcon` or installing application FDs from generic kernel startup code.

The transport follows the VIRTIO 1.2 multiport control protocol (`DEVICE_READY`,
`PORT_READY`, `PORT_OPEN` and port names), and adds no R0 file-syscall gate.
For non-terminal runs QEMU's debug UART is written to a private log; stdout
and stderr remain independent. `--console-log PATH` is available for that log
and is rejected for terminal bundles.

For `terminal=true`, env owns the host terminal in raw mode and forwards UART
bytes through a bounded socket bridge. QEMU has a separate process group and
no host TTY descriptors, so closing the host PTY does not kill the VM before
guest hangup processing. A separate named `gflux.terminal` virtio port carries
resize/hangup/control messages to guest PID1; Linux `TIOCSWINSZ` and
`TIOCVHANGUP` provide the actual signals and descriptor behavior. Keyboard
Ctrl-C/Ctrl-Z still pass through guest N_TTY. Initial size comes from OCI
`consoleSize`; subsequent host `SIGWINCH` updates it. Host terminal attributes
and fd flags are restored on normal exit and setup failure. The private launch
description is `GFLXOCI6`; rebuild the image and env together.

Compile `tests/apps/terminal.c` with `cc -O2 -Wall -Wextra -Werror` as
`/bin/terminal-check` in the dedicated rootfs (with `/work` present), then run:

```sh
sudo -n python3 tests/integration/test-oci-terminal.py --env /path/to/gflux-env \
  --image /path/to/gflux-oci.iso --rootfs /path/to/dedicated-rootfs \
  --virtiofsd /path/to/virtiofsd
```

The harness uses a real host PTY: two size changes must generate guest SIGWINCH;
closing its master must generate SIGHUP/SIGCONT, read EOF and write/ioctl EIO.
It verifies terminal/flag restoration after normal exit and failed exec, and
records hashes, configs, terminal logs and a guest-written hangup result.
The PTY harness must run as root, not wrap only the env child in sudo.

Reproduce the independent-stream check with the tracked fixture:

```sh
mkdir -p build/oci-stdio
cp tests/apps/oci-stdio-config.json build/oci-stdio/config.json
python3 tests/integration/test-oci-stdio.py -- sudo -n env PATH=/usr/sbin:/usr/bin:/sbin:/bin \
  target/release/gflux-env run-bundle --name gflux-stdio --image build/gflux-oci.iso \
  --bundle build/oci-stdio --backend-cpu 0 --cpus 4 --memory 256M \
  --accel kvm --host-cpus 2,3,4,5 --virtiofsd /path/to/virtiofsd
```

The fixture consumes stdin EOF, produces `OUT:hello` only on stdout and `ERR`
only on stderr, then exits 7.

Bootstrap diagnostics use a separate CLOEXEC UART descriptor; application
streams contain only application bytes. LTP captures this UART with
`--console-log` in a separate `.boot.log` and validates the native runtime
there. An emulator exit without a drained guest result is a runtime failure.

For binary, backpressure, early-close and signal regressions, compile
`tests/apps/stdio.c` with `cc -O2 -Wall -Wextra -Werror`
as `/bin/stdio-check` in the dedicated guest rootfs. On the VM host, run the
whole harness as root so an intermediate sudo process cannot keep child
stdio pipes open:

```sh
sudo -n python3 tests/integration/test-oci-streams.py --env /path/to/gflux-env \
  --image /path/to/gflux-oci.iso --rootfs /path/to/dedicated-rootfs \
  --virtiofsd /path/to/virtiofsd
```

This checks 2 MiB plus 137 binary bytes in each direction, delayed stdout
consumption, pipe/epoll behavior, EOF before process exit, EPIPE when the
receiver closes, signals after both outputs close, and no inherited bootstrap
FDs. It also checks failed exec diagnostics and deliberately quits only its
own QEMU via QMP to verify that emulator exit 0 cannot imply application
success. Each case saves its config, boot log, raw streams and artifact hashes.

Build the guest-only test with the existing patched Flux glibc:

```sh
GFLUX_LIBC_ROOTFS="$PWD/build/tty-rootfs" \
  GFLUX_LIBC_INIT_SOURCE="$PWD/tests/apps/linux-tty-init.c" \
  scripts/build-libc-init.sh
GFLUX_INITRAMFS_SOURCE="$PWD/build/tty-rootfs" \
  GFLUX_R3_IMAGE_OUTPUT="$PWD/build/r3-mpk-image" make build-r3-image
GFLUX_R3_ELF="$PWD/build/r3-mpk-image/gflux.elf" make build-r0
GFLUX_IMAGE="$PWD/build/gflux-with-r3.iso" GFLUX_CPUS=4 GFLUX_ACCEL=tcg \
  python3 tests/integration/test-console.py -- scripts/run-r0.sh
```

The host driver waits for guest prompts before sending canonical input,
Ctrl-D, raw control bytes, Ctrl-C and Ctrl-Z. Success requires real guest
read/termios/signal/wait results, controlling-terminal ownership, window
ioctls/SIGWINCH and MPK. Init remains the reaper while an ordinary child owns
the job-control test. Use the same driver with `gflux-env run-r0 --accel kvm
--host-cpus 2,3,4,5 --cpus 4 ...` for fixed-placement hardware testing.

## External design documents

The current design boundary and remaining-work list live outside this Git
repository: [current design and roadmap](/home/oslab/flux-gr3/design.md).
The older external goal/proposal/progress files have been consolidated and
retired; they are not additional implementation instructions.

Core leasing remains paused. The active scope is one VM, one R3 Linux and
application/OCI compatibility. Implementation/usage notes and versioned test
reports stay beside the code and tests; raw experiment evidence and recovery
copies stay in the outer workspace. Guest OCI init lives in `userspace/oci-init/`.
Do not recreate an in-repository design archive or mistake historical results
for a current full-system validation.

### Runtime reservations and application queries

`get_mempolicy(MPOL_F_ADDR)` and ptrace word accesses reject runtime-reserved
addresses, including the syscall trampoline at zero. The policy wrapper keeps
Linux's earlier nodemask-size and invalid-flag errors, then delegates valid
application queries to the unchanged generic policy implementation. Ordinary
application VMAs remain queryable even with PROT_NONE and without populated
pages. Ptrace GETREGS/SETREGS and ordinary application data access retain their
existing paths; PEEK/POKE check the complete word against the application range.

The original LTP `get_mempolicy02` and `ptrace06` PASS on the MPK-enabled
candidate, as do `get_mempolicy01` and `ptrace01/02`. The standalone
`tests/apps/mempolicy-query.c` fixture verifies error precedence, unchanged
outputs on rejection and PROT_NONE queries. `tests/apps/ptrace-runtime.c`
verifies application reads/writes, rejection of runtime reads/writes and a
successfully resumed child. Both fixtures PASS in fresh ar200ca VMs.
`make check` and full MPK-off/on R3 builds passed. The fault/return fast paths
also compile without MPK after guarding their MPK-only XOL state accesses.
These focused results do not replace the previous full LTP count.

### Initial exec image publication

Binfmt prepares immutable execution images in its newly installed mm before
application execution. That mm has its own uaccess SRCU domain, and current-task
argument copies have finished before image construction. Initial image
publication therefore uses an explicit exec-only entry that omits the empty
SRCU reader wait. It retains the mmap write-lock barrier for remote GUP,
transaction exclusion, source-VMA revalidation and sealed RX backing. Runtime
mmap and in-place rewriting use the ordinary publication entry with its full
reader wait. The exec-only entry requires `current->in_execve`.

The isolated MPK build and eight existing execution-image regressions PASS
(basic, fixed, mutable, closed-source, unsafe, UFFD minor, noexec source and
boundaries), as do the original ptrace01/02/06 commands. A traced CPUhog startup
control records execve durations of 1.160, 0.858 and 0.782 ms; these are
instrumented observations, not a general overhead estimate. The unchanged
controller FJ component completes with 16 TPASS and six TFAIL: five failures
also occur on stock 6.6, and case11 still terminates on SIGUSR1. Thus the
controller startup difference remains unresolved. This
change does not establish a new full LTP result or repair the inotify fault.
