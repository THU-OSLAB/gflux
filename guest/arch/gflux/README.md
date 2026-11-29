# Native x86-64 architecture port

`guest/arch/gflux` is the guest architecture. It holds one Kconfig, one Makefile
and one Kbuild; the Linux 7.2 API adapters share the arch root and
`include/asm/` rather than a per-version directory. `arch/x86/` keeps the ISA
implementation and `host/<implementation>/` the code that belongs to one host
implementation. The upstream `guest/linux/arch/x86` tree is still used for
selected Linux instruction-decoder implementations.

## Source ownership

| Location | Owns |
| --- | --- |
| `include/asm/` | Native architecture interfaces and x86 instruction helpers |
| `include/asm/fpu/` | Standard Linux FPU consumer interfaces |
| `kernel/setup.c`, `platform.c` | Linux boot integration and host platform binding |
| `kernel/cpu.c` | CPUID capabilities, CPU identity and driver feature matching |
| `kernel/proc_cpuinfo.c` | `/proc/cpuinfo` formatting, only with `CONFIG_PROC_FS` |
| `kernel/uaccess.c`, `include/asm/uaccess_guard.h` | Exact-range admission, SRCU copy lifetime and fault retry in MPK-on/off builds |
| `kernel/fpu.c` | Initial xstate, feature sizing and task/kernel FPU lifecycle |
| `kernel/entry.S`, `syscall.c` | Register entry/return assembly and syscall dispatch |
| `kernel/irq.c`, `exception.c`, `return.c` | Delegation, fault handling and committed returns |
| `kernel/process.c`, `exec.c`, `signal.c` | Task switches/fork, exec admission and signal frames |
| `kernel/rewrite.c`, `xol.c` | Instruction rewriting and out-of-line instruction execution |
| `kernel/ioport.c` | Explicit unsupported port permissions and denied-I/O fault decoding |
| `kernel/syscalls/` | Linux syscall-number table and generated-header rules |
| `mm/syscall.c` | VMA syscalls, rewrite-range publication and executable-map transactions |
| `mm/return.c` | Restore-operand mapping allocation and reclamation |
| `lib/` | memcpy/memmove/memset assembly implementations |
| `crypto/` | Optional SIMD/CPU-accelerated algorithms |

IRQ return helpers are private C functions; `entry.S` owns hardware-frame capture
and committed restore assembly, without forwarding-only return trampolines.
Uaccess permission checks do not depend on a syscall nesting counter.

The syscall dispatcher does not own VMA locking or executable mapping lifetime.
It invokes the MM wrappers through the normal syscall table. Likewise, CPU
identification invokes the FPU initializer but does not own xstate storage.
`kernel/time.c` supplies the non-TSC fallback; `tsc.c` is the TSC clocksource,
and `timer.c` is the sidecar clockevent. They are distinct responsibilities.

Architecture-standard x86 symbol names and instruction-specific assembly
filenames remain meaningful and are not mechanically renamed.

## Include convention

Within each uninterrupted include block, use these groups, separated by one
blank line:

1. Linux core headers (`linux/`).
2. Other subsystem headers, such as `crypto/` and `net/`.
3. Architecture interfaces (`asm/` and `asm-generic/`).
4. Explicit wire/public interfaces (`uapi/`).

Preserve relative order inside each group. Do not move includes across a macro,
conditional or dependency comment: some Linux headers instantiate definitions
from preceding context. Generated implementation fragments such as
`xol-core.inc` and the syscall table remain at their expansion sites.

## Local code browsing from a remote build

After a successful build on 5418, run from the outer project checkout:

```sh
python3 scripts/sync-linux-compdb.py \
  --host tiankaifu@100.100.0.47 \
  --remote-root /mnt/u/tiankaifu/gflux-proj \
  --remote-build /mnt/u/tiankaifu/gflux-proj/build/r3-image
```

This performs **no local compilation**. It runs Linux's compilation-database
generator on the build host, using the objects actually linked into vmlinux,
copies generated headers/sources to `build/r3-index/`, and rebases source,
working-directory and include paths into the current checkout.

The outer `compile_commands.json` is usable by clangd for guest C/assembly
browsing. `.clangd` removes GCC-only flags from clangd's interpretation;
the database retains the actual compiler arguments. Rust code continues to
use rust-analyzer and the Cargo workspace, not a C compilation database.

Use a single completed MPK/SMP configuration at a time. After changing the
configuration, source layout or generated headers, finish the remote build and
run the synchronization again. The database and index mirror are generated,
ignored artifacts; `build/r3-index/index-source.json` records their provenance.

### Rust IDE checks

The Cargo workspace contains a host program and a bare-metal kernel. host's
binary has its own entry and panic handler, so its Cargo target disables the
standard test/bench harness. Library unit tests remain enabled.

Use the rust-analyzer component matching the pinned stable toolchain:

```sh
rustup component add rust-analyzer --toolchain stable
rustup which --toolchain stable rust-analyzer
python3 scripts/check-editor-rust.py
```

Set `rust-analyzer.linkedProjects` to this checkout's `Cargo.toml` and
`rust-analyzer.server.path` to the executable printed above. Keep build-script
and proc-macro support enabled so the generated host ABI modules and serde
derives are available. Use this on-save check command:

```json
{
  "rust-analyzer.linkedProjects": ["Cargo.toml"],
  "rust-analyzer.cargo.buildScripts.enable": true,
  "rust-analyzer.procMacro.enable": true,
  "rust-analyzer.cargo.targetDir": true,
  "rust-analyzer.check.overrideCommand": ["python3", "scripts/check-editor-rust.py"]
}
```

The override streams Cargo JSON diagnostics for the host workspace (including
library tests), then checks the host binary for `x86_64-unknown-none`. Do not set
the entire workspace's Cargo target to the bare-metal triple: gflux-manager needs
the host platform and standard library. When opening the parent workspace,
use `gflux-proj/Cargo.toml` as the linked-project path. See the
[rust-analyzer configuration reference](https://rust-analyzer.github.io/book/configuration).
