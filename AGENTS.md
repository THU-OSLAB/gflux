# gflux agent rules

These rules apply to every change in this repository. Imported Linux and
third-party code keeps its upstream conventions.

## Project scope

- gflux is a secure container comparable to gVisor. It runs on a Linux machine directly or inside a VM. The target is x86-64 only. Do not add RISC-V, Arm or other ISA code.
- Layer names (use exactly these in code, build variables, Kconfig, logs and docs):
  - **guest** (`guest/`): the gflux Linux kernel (Linux 7.2) that runs deprivileged and serves application syscalls, faults and interrupts. There is no second Linux version tree.
  - **host** (`host/`): the privileged layer the guest delegates to, which owns the switcher, application page tables and CPU lending. Two implementations: `host/linux` (a Linux kernel module plus the host process that runs the guest kernel, on bare metal or inside a VM) and `host/uos` (the custom Rust kernel). `GFLUX_HOST=linux|uos` selects it.
  - **manager** (`manager/`): OCI runtime and lifecycle control outside the sandbox. When gflux runs inside a VM, the outer side is called the VMM and the hypervisor; do not call it host.
- Use only the layer names above; do not name layers by privilege rings, VM nesting levels, or implementation history. Under host/linux the guest kernel runs inside the "host process"; each guest CPU is one "host thread" of that process, which calls the RUN ioctl, and the address space of the host process is the "host mm". A CPU of the VM that gflux itself runs in is a "VM CPU". A "guest task" is a task scheduled by the guest kernel. Keep these terms distinct.
- gflux does not depend on UINTR, MPK/PKU or binary rewriting. Applications run on their own page tables; every entry from an application into the guest kernel (syscall, fault, interrupt) goes through the host switcher. Do not reintroduce instruction scanning, XOL, PKRU handling or UINTR paths.
- The host/linux switcher is part of the loadable kernel module. Do not patch the host Linux kernel. Like the module form of PVM and lguest, the switcher swaps MSR_LSTAR and IDTR when it enters or leaves the sandbox; application syscalls and faults switch directly to the guest kernel inside the switcher, and a hypercall switches directly back. The host Linux kernel runs with KPTI off (`pti=off`).
- Applications use their own unmodified libc. There is no gflux libc and no call gate page.
- Do not add SPDK, DPDK, RDMA, kernel-bypass drivers, performance probes, path/fault/CPU statistics counters or selftest hooks to the product code.

## Code structure

- Rust code follows the layout style of ArceOS: one crate per responsibility a caller can name, a small public interface in the crate root, private implementation modules.
- Use the standard Cargo layout. A crate keeps sources in `src/`. A binary is either `src/main.rs`, `src/bin/<name>.rs` (single file) or `src/bin/<name>/main.rs` with its private modules beside it. Do not mix a `src/bin/<name>.rs` with a `src/bin/<name>/` directory. Do not use `#[path]` to pull sources from another directory or crate.
- Keep the top level small: `abi/`, `init/`, `manager/`, `host/`, `guest/`, `scripts/`, `playground/`, `third-party/`.
- Avoid macros. Prefer functions, constants, `const fn`, traits and generics. Use `macro_rules!` only when no ordinary language construct can express the code; in C, use `static inline` functions and enums instead of function-like macros.
- Keep conditional compilation minimal. A feature that is always on for the supported configuration is not a Kconfig option and has no `#ifdef`/`cfg`. Do not keep compatibility switches, legacy aliases, or fallback paths for removed features.
- Trust model: the page-table switcher is the isolation boundary between an application and the guest kernel. The guest kernel and the host/linux host process are one trust domain. Do not add defenses that only made sense when the application and the guest kernel shared an address space: no classification of interrupted contexts, return-window/red-zone checks, protected return areas, executable-page admission, per-entry domain re-checks, root generation checks on every switch, or "impossible caller" branches. The guest kernel has one syscall entry and one return path; do not add fast/slow/direct variants of the same path.
- Validate only at trust boundaries: application input entering the guest kernel, guest requests entering the host, and external input (OCI JSON, CLI, files). Inside one component, rely on its invariants. Do not add repeated range checks, redundant `validate_*` helpers, defensive re-checks of values the caller already guaranteed, or "impossible" error paths. Use `debug_assert!`/`BUG_ON` for real internal invariants.
- Prefer asm-generic headers: an arch header that is equivalent to `asm-generic` is replaced by `generic-y` in Kbuild. The guest/host ABI has one header and one matching Rust module.
- Name files and modules by responsibility: the name says what the file owns. Do not use filler words such as `-api`, `sys`, `common`, `utils`, `misc`, `helper`, `software`, or names that describe history or a mechanism that was replaced. C files use underscores, following Linux.
- Do not keep empty functions, stubs that only return 0 or a constant, empty `#ifdef` blocks or one-line forwarding wrappers. Delete them and update the callers. For a hook Linux expects from an architecture, use the kernel's generic or default implementation unless gflux needs different behavior.
- When code is removed, remove it completely: its callers, ABI fields, constants, Kconfig entries, build rules, docs and tests. Do not leave stubs that return `EOPNOTSUPP` for removed features.

## Formatting and module boundaries

- Use rustfmt. Format touched crates with `cargo fmt -p <package>`; the workspace check is `cargo fmt --all -- --check`.
- Choose names that identify the owner of state, for example separate names for a host thread, a VM CPU and a guest task when all three appear in one operation.

## Rustdoc and comments

- Write documentation and comments in English. Start a crate or public module with a short `//!` description of its job. Use `///` on public items to describe the contract from the caller's point of view.
- State details that affect correct use: clock, units, owner, cancellation guarantees, required preemption or interrupt state.
- Give each public unsafe function a `# Safety` section. At an unsafe operation, use a short `// SAFETY:` comment when the justification depends on an invariant established elsewhere.
- Explain why an ordering, hardware sequence or teardown step is required, beside the operation. Do not put experiment history, benchmark results or iteration notes in code comments.

## Tests, docs and state

- Tests do not live in this repository. Only inline Rust unit tests (`#[cfg(test)] mod tests`) stay beside the code. Every other test (ABI checks, VM boots, OCI/Docker, LTP, desktop, benchmarks) lives in the separate test repository `~/gflux-project/tests` on oslab, organized by its own README.
- Design documents and experiment notes do not live in this repository. The repository keeps only `README.md`, this file and short per-component READMEs.
- `~/gflux-project/state/` is the record of iteration state, one directory per day: append one section per step to `state/YYYY-MM-DD/log.md` with the commit, what changed, what was verified (command and result) and what remains, and keep `state/README.md` (current status) up to date. Raw logs go to NFS `/mnt/u/tiankaifu/gflux-project/results/` and are only indexed from the daily log. Design documents live in `~/gflux-project/design/` and are written in Chinese; `~/gflux-project/AGENTS.md` is the entry point.
- Build and run tests on the development machines (100.100.0.45, .47, .51), never on oslab; oslab only holds the repositories and runs git. Do not rsync source trees. Run `~/gflux-project/tests/lib/devsync.sh <name>` on oslab: it pushes a snapshot of the working tree (including uncommitted files) to the bare repository `~/gflux-project/gflux.git` on the shared development NFS home and resets the worktree `~/gflux-project/wt/<name>` to it. Only changed objects travel and ignored build outputs stay, so builds are incremental. Use one worktree name per parallel task.

## Working style

- Do only what the task asks. Do not add unrequested features or redesigns. Reuse existing code when it already does the job.
- Do not run repeated test rounds or re-verify unchanged results. Run the smallest check that decides the next step; when it fails, read the error and fix it.
- Refactor aggressively when it simplifies the project; do not preserve old names or compatibility layers.
- Do not commit a change before it is finished: the code is complete, comments describe the new behavior, all builds pass and the change has passed review. Keep work in progress uncommitted and build it through `devsync.sh`. Do not commit mechanical intermediate states. Do not push to other remotes unless asked.
- Removing a mechanism such as UINTR or MPK changes the architecture. Rewrite the affected code and its comments for the new design; do not just delete fields and replace words in comments.
