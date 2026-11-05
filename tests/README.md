# Tests

Run commands from the repository root. Tests are grouped by execution environment;
application fixtures and build fragments are shared rather than copied per driver.
R3 selftests and R0 C/assembly fixtures live here. R0 Rust tests stay inside R0:
`src/boot/tests.rs` holds the live boot checks, `#[cfg(test)] mod tests` holds host
unit tests beside their implementation, and `perf` holds optional measurement code.

| Directory | Purpose | Entry point |
| --- | --- | --- |
| `r0/bootstrap/` | R0 C/assembly CPL3 fixtures | R0 build + VM smoke |
| `r0/perf/` | Optional R0 C benchmark payload | R0 feature builds |
| `r3/` | Linked Linux selftests, included private-state checks and Kbuild rules | `CONFIG_GFLUX_SELFTEST` guest |
| `unit/` | Host-side source, patch transaction, ABI helper and tool checks | `make check` / `make check-linux-abi` |
| `abi/` | Small C probes compiled by the local gate | `make check-linux-abi` |
| `integration/` | Real R0/OCI guest regressions and playground checks | Explicit VM-host arguments; see each driver's `--help` |
| `bench/` | Timing drivers and native Linux comparison-image builder | Explicit matching images, rootfs, CPU profile and output paths |
| `apps/` | Guest programs, OCI configurations and LTP fixtures | Build on the VM test host, with the intended runtime |
| `configs/` | Supported build variants and fork failure injection | Merge into a dedicated test image |

`make check` is the precommit gate: patch round trips, Rust checks, R0 feature
links, and R3 source/ABI checks. `make check-linux-abi` is its narrower C/helper gate.
Maintained Linux patches are applied transactionally and restored afterward.
These checks do not boot a guest. `make test` builds R0 and runs
`integration/smoke-r0.sh`; OCI drivers separately boot their supplied images.
Use the configured build/VM host for compilation and guest execution.

## Choosing a guest regression

| Area | Driver / fixtures |
| --- | --- |
| Faults, signals, xstate, CALL FPU, rseq, PKU denials | `integration/test-oci-fault-state.py --program NAME` |
| Syscall work, seccomp, tracing and dispatch | `integration/test-oci-syscall-work.py`, `test-oci-syscall-dispatch.py` |
| Execution backing and rewriting | `integration/test-oci-exec-image.py`, `test-oci-fork-rewrite.py`, `test-oci-rewrite-libraries.py` |
| Immutable-root fork, COW, THP/table recycling | `integration/test-oci-immutable-fork.py`, `test-oci-cow.py`, `test-oci-pt-recycle.py` |
| Console, stdio, streams and terminal | `integration/test-{console,oci-console,oci-stdio,oci-streams,oci-terminal}.py` |
| LTP | `integration/run-ltp-native.py`; full-run tooling/evidence belongs to sibling `artifact/scripts/ltp/` |

The fault-state driver accepts `--env`, `--image`, `--rootfs`, `--payload`,
`--virtiofsd`, and a new `--output` directory. It records launch hashes, logs,
and `result.json`, including partial output on timeout. It requires root on
the VM host. `--timeout` defaults to 90 seconds.

- `native-rseq-return` requires the modified runtime's extended automatic rseq
  registration and `CONFIG_DEBUG_RSEQ=n`; it expects 20,000 publications.
- `native-kernel-pkey` requires MPK and `--kernel-address ADDRESS`, taken from
  a writable key-zero symbol such as `_sdata` in the **matching guest ELF**.
  Obtain it with `nm -n path/to/gflux.elf`; do not reuse an address from another
  build. The C fixture accepts the same address as its sole argument. This
  avoids assuming that physical 4 GiB belongs to the selected RAM allocation.
- AVX/opmask fixtures require the corresponding guest CPU features.
- `apps/cow-debug.c` remains a separate TF+COW regression: the general fault
  fixture covers TF demand faults and COW independently, not their combination.

## Documentation

Current protocols and pinned performance reports are indexed in
[docs/README.md](../../docs/README.md). Results describe their recorded source
and configuration; they do not certify later checkouts.
