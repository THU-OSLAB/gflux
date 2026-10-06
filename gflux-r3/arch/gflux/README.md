# Native x86-64 architecture port

`arch/gflux` is already the architecture boundary. There is no second
`include/asm/x86` or `kernel/x86` layer. The sibling upstream `arch/x86`
is still used for selected Linux instruction-decoder implementations and is
not a compatibility backend.

## Source ownership

| Location | Owns |
| --- | --- |
| `include/asm/` | Native architecture interfaces and x86 instruction helpers |
| `include/asm/fpu/` | Standard Linux FPU consumer interfaces |
| `kernel/setup.c`, `platform.c` | Linux boot integration and R0 platform binding |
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

FNET and SPDK are retained in `drivers/`; this layout change does not enable
or migrate them. Architecture-standard x86 symbol names and instruction-specific
assembly filenames remain meaningful and are not mechanically renamed.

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
python3 scripts/sync-r3-compdb.py \
  --remote-root /tmp/gflux-build.pJfdnPJQ \
  --remote-build /tmp/gflux-build.pJfdnPJQ/build/r3-mpk-image
```

This performs **no local compilation**. It runs Linux's compilation-database
generator on the build host, using the objects actually linked into vmlinux,
copies generated headers/sources to `build/r3-index/`, and rebases source,
working-directory and include paths into the current checkout.

The outer `compile_commands.json` is usable by clangd for R3 C/assembly
browsing. `.clangd` removes GCC-only flags from clangd's interpretation;
the database retains the actual compiler arguments. Rust code continues to
use rust-analyzer and the Cargo workspace, not a C compilation database.

Use a single completed MPK/SMP configuration at a time. After changing the
configuration, source layout or generated headers, finish the remote build and
run the synchronization again. The database and index mirror are generated,
ignored artifacts; `build/r3-index/index-source.json` records their provenance.
