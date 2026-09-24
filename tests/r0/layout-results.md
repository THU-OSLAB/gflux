# Native layout and code-browsing validation (2026-09-24)

Checkpoint committed before the new layout work:
`7578c8e31 refactor(r3): organize native entry paths and share timer deadlines`.
The unrelated existing whitespace change on syscall table row 32 was excluded
from that commit and remains preserved in the moved table.

## Scope

- Removed custom `include/asm/x86/` and `kernel/x86/` directories.
- Merged duplicate headers; retained x86 symbols required by Linux.
- Combined CPU discovery/matching in `kernel/cpu.c`; FPU setup and lifecycle
  now share `kernel/fpu.c`.
- Split syscall dispatch from MM mapping transactions and I/O permission policy.
- Moved assembly primitives to `lib/` and accelerated algorithms to `crypto/`.
- Normalized include groups without sorting within dependency-sensitive groups
  or crossing conditionals/macros/comments.
- FNET/SPDK remain present. FNET's TSC include follows the new header path;
  no backend implementation was changed.

## 5418 validation

All compilation and clangd parsing checks ran on oslab-xeon-5418. No local
kernel compilation was performed. Standard KVM remains loaded.

| Check | Result |
| --- | --- |
| R3 + R0 builds: SMP MPK-on/off, UP MPK-on | Passed |
| KVM application regressions: MPK-on 25 s, off/UP 12 s each | Passed |
| make check: 21 Env and 75 R0 library tests, C ABI tests | Passed |
| Native layout/include-group checker | Passed |
| Compilation command path/quoting tests | 2 passed |
| clangd: kernel syscall, IRQ, FPU, MM syscall | 0 errors each |
| clangd with only mirrored generated inputs: kernel/MM syscall and generic TCP | 0 errors each |

The compilation database contains 1,754 commands from the objects actually
linked into the MPK-on vmlinux. Local source paths and build-relative generated
headers are rebased to this checkout and `build/r3-index/`. The mirror check
uses a copy of those indexing inputs on 5418, not the full original build
directory. This validates path translation without compiling locally.

Two GCC-only flags are removed only by `.clangd`, not from real compiler
commands: `-fconserve-stack` and `-fno-allow-store-data-races`.

`compile_commands.json`, `build/`, and `.cache/` are ignored generated
artifacts. See the architecture README for the refresh command.

## Evidence

5418 evidence directory: `/tmp/gflux-build.pJfdnPJQ/evidence-layout/`.

| Image | SHA256 |
| --- | --- |
| mpk-final.iso | `70f49fd5a62be95b5b3ed9ce2cec16da93a7646d760c2dc217ff5835a2c96b17` |
| off-final.iso | `bf5d35cf2c4fe679d720000605cee4c2d642545b47758ae8ff8dbee73aa2a0e2` |
| up-return-final.iso | `17f60f28e408614b1943e6689b3165f47e359774385d658e48c8b1689b65f681` |

Smoke logs: `smoke-{mpk,off,up-return}.log`.
Build/check logs: `/tmp/gflux-layout-final-*.log`,
`/tmp/gflux-layout-check.log`.
clangd logs: `/tmp/gflux-clangd-{kernel-syscall,kernel-irq,kernel-fpu,mm-syscall}.log`
and `/tmp/gflux-index-proof-*.log`.

This round does not establish a new IPI performance result. Its changes are
organization, explicit dependency cleanup, and browsing support.
