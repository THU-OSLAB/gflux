# gflux agent rules

These rules apply to every change in this repository. Imported Linux and
third-party code keeps its upstream conventions.

## Project scope

- gflux is a secure container that runs inside one VM, comparable to gVisor in a VM. The target is x86-64 only. Do not add RISC-V, Arm or other ISA code.
- L2 is the single LibOS Linux kernel (`l2/`, Linux 7.2). There is no second Linux version tree.
- L1 is the privileged layer that L2 delegates to. It has two implementations: `l1/linux` (guest Linux kernel module plus host process) and `l1/uos` (the custom Rust kernel). `GFLUX_L1=linux|uos` selects it.
- Use the terms L1 and L2 in code, build variables, Kconfig, logs and docs. Do not introduce or keep `gr0`, `gr3`, `R0`, `R3`, `monitor` or `backend` as names for these layers. "Linux worker thread" means a thread of the L1 Linux process; "vCPU" means a VM CPU; "L2 task" means a task scheduled by L2.
- gflux does not depend on UINTR, MPK/PKU or binary rewriting. Applications are isolated from L2 by separate page tables; entry into L2 from an application (syscall, fault, interrupt) goes through the L1 switcher. Do not reintroduce instruction scanning, XOL, PKRU handling or UINTR paths.
- Do not add SPDK, DPDK, RDMA, kernel-bypass drivers, performance probes, path/fault/CPU statistics counters or selftest hooks to the product code.

## Code structure

- Rust code follows the layout style of ArceOS: one crate per responsibility a caller can name, a small public interface in the crate root, private implementation modules.
- Use the standard Cargo layout. A crate keeps sources in `src/`. A binary is either `src/main.rs`, `src/bin/<name>.rs` (single file) or `src/bin/<name>/main.rs` with its private modules beside it. Do not mix a `src/bin/<name>.rs` with a `src/bin/<name>/` directory. Do not use `#[path]` to pull sources from another directory or crate.
- Keep the top level small: `abi/`, `init/`, `manager/`, `l1/`, `l2/`, `include/`, `scripts/`, `playground/`, `third-party/`.
- Avoid macros. Prefer functions, constants, `const fn`, traits and generics. Use `macro_rules!` only when no ordinary language construct can express the code; in C, use `static inline` functions and enums instead of function-like macros.
- Keep conditional compilation minimal. A feature that is always on for the supported configuration is not a Kconfig option and has no `#ifdef`/`cfg`. Do not keep compatibility switches, legacy aliases, or fallback paths for removed features.
- Validate only at trust boundaries: application input entering L2, L2 requests entering L1, and external input (OCI JSON, CLI, files). Inside one component, rely on its invariants. Do not add repeated range checks, redundant `validate_*` helpers, defensive re-checks of values the caller already guaranteed, or "impossible" error paths. Use `debug_assert!`/`BUG_ON` for real internal invariants.
- When code is removed, remove it completely: its callers, ABI fields, constants, Kconfig entries, build rules, docs and tests. Do not leave stubs that return `EOPNOTSUPP` for removed features.

## Formatting and module boundaries

- Use rustfmt. Format touched crates with `cargo fmt -p <package>`; the workspace check is `cargo fmt --all -- --check`.
- Choose names that identify the owner of state, for example separate names for a Linux worker thread, a vCPU and an L2 task when all three appear in one operation.

## Rustdoc and comments

- Write documentation and comments in English. Start a crate or public module with a short `//!` description of its job. Use `///` on public items to describe the contract from the caller's point of view.
- State details that affect correct use: clock, units, owner, cancellation guarantees, required preemption or interrupt state.
- Give each public unsafe function a `# Safety` section. At an unsafe operation, use a short `// SAFETY:` comment when the justification depends on an invariant established elsewhere.
- Explain why an ordering, hardware sequence or teardown step is required, beside the operation. Do not put experiment history, benchmark results or iteration notes in code comments.

## Tests, docs and state

- Tests do not live in this repository. Only inline Rust unit tests (`#[cfg(test)] mod tests`) stay beside the code. Every other test (ABI checks, VM boots, OCI/Docker, LTP, desktop, benchmarks) lives in the separate test repository `~/gflux-project/tests` on oslab, organized by its own README.
- Design documents and experiment notes do not live in this repository. The repository keeps only `README.md`, this file and short per-component READMEs.
- `~/gflux-project/state/state.md` is the single record of iteration state. Append one dated section per step: commit, what changed, what was verified (command and result), what remains. Raw logs go to NFS `/mnt/u/tiankaifu/gflux-project/results/` and are only indexed from state.md.
- Build and run tests on the development machines (100.100.0.45, .47, .51), not on oslab. oslab holds the repositories.

## Working style

- Do only what the task asks. Do not add unrequested features or redesigns. Reuse existing code when it already does the job.
- Do not run repeated test rounds or re-verify unchanged results. Run the smallest check that decides the next step; when it fails, read the error and fix it.
- Refactor aggressively when it simplifies the project; do not preserve old names or compatibility layers.
- Commit at meaningful milestones with a message that states the change. Do not push to other remotes unless asked.
