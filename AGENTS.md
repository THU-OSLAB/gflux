# gflux Rust conventions

These rules apply to project-owned Rust code. Use the workspace toolchain. Keep changes to imported Linux and third-party code consistent with their upstream conventions.

## Formatting and module boundaries

- Use rustfmt. Format the crates touched by a change with `cargo fmt -p <package>`. The workspace formatting check is `cargo fmt --all -- --check`.
- Give each crate a single responsibility a caller can name. Keep its public interface in the crate root or a small public module. Keep implementation modules private unless another crate needs their interface.
- Choose names that identify the owner of state. For example, use separate names for a Linux worker thread, a guest vCPU, and a gr3 task when all three appear in one operation.

## Rustdoc and comments

- Write Rust documentation and code comments in English. Start a crate or public module with a short `//!` description of its job. Use `///` on public types and functions to describe the contract from the caller's point of view.
- State details that affect correct use. For a timer, document its clock, units, owner, and what cancellation guarantees. For a per-CPU accessor, state whether callers must disable preemption or interrupts.
- Give each public unsafe function a `# Safety` section listing the caller's obligations. State the required lifetime, alignment, CPU affinity or exclusion when applicable. At an unsafe operation, use a short `// SAFETY:` comment when its justification depends on an invariant established elsewhere.
- Explain why an ordering, hardware sequence or teardown step is required. Keep the explanation beside the operation it justifies. Put experiment history, benchmark results and iteration notes in the project state or NFS archive.
- Use intra-doc links such as `[\`TypeName\`]` when the reader needs a related type's contract. Keep names and links current when moving a module.

## Reference

ArceOS checks formatting in CI, publishes Rustdoc and demonstrates module-level documentation and explicit safety contracts in axhal. The crate-boundary, naming and safety-comment guidance above is the gflux application of those practices.

- [ArceOS formatting workflow](https://github.com/arceos-org/arceos/blob/8d2e6f97efc4a67359b99db5e519a55b7067b524/.github/workflows/build.yml)
- [ArceOS documentation workflow](https://github.com/arceos-org/arceos/blob/8d2e6f97efc4a67359b99db5e519a55b7067b524/.github/workflows/docs.yml)
- [axhal crate documentation](https://github.com/arceos-org/arceos/blob/8d2e6f97efc4a67359b99db5e519a55b7067b524/modules/axhal/src/lib.rs)
- [axhal per-CPU safety contracts](https://github.com/arceos-org/arceos/blob/8d2e6f97efc4a67359b99db5e519a55b7067b524/modules/axhal/src/percpu.rs)
