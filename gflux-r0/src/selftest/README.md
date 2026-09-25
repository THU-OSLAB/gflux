# R0 bootstrap selftests

`mod.rs` is the only boot-test coordinator (`early`, then `workers`). It keeps
the existing handshake ordering; `startup.rs` does not enumerate individual
checks, and `main.rs` does not forward test functions.

- `smp.rs`: boot notification/TLB/fault/MPK checks, control-page ABI, and test
  observations. Owner-only fault statistics use plain per-CPU data; cross-CPU
  evidence uses atomics or one-time publication in separately aligned storage.
- `tlb.rs`: boot-root switching and PCID checks.
- `user.S`, `notification.S`, `irq_enable.c`: linked freestanding CPL3 fixtures.

The two white-box Rust test files are declared as children of `smp` and `tlb`
through local `#[path]` declarations. This preserves Rust's private-state
boundary without exporting runtime internals to an unrelated test module.
They remain in this directory for review, not in a new artificial SMP tree.

These are in-kernel boot checks, not host unit tests. The worker fixture also
provides the parked CPL3 state and initial stack used for Linux handoff; there
is no pretend `selftest=off` switch that leaves that protocol half-initialized.
Pure Rust unit tests stay beside their library implementations; external
drivers, ABI tests, scripts and measurement records remain in outer `tests/`.
