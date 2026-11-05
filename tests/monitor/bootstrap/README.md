# R0 bootstrap fixtures

C/assembly fixtures are kept here; their Rust coordinator lives in
`backends/monitor/src/boot/tests.rs`, together with the SMP and TLB boot checks.

`user.S`, `notification.S`, and `irq_enable.c` are linked into the real R0
boot image. The parked CPL3 payload participates in Linux CPU handoff, so
these are live boot checks, not the host's `cargo test` harness.

Pure Rust policy tests remain in `#[cfg(test)] mod tests` next to their code.
Optional Rust timing instrumentation is in `backends/monitor/src/perf/`; its C payload
lives in `tests/monitor/perf/`.
