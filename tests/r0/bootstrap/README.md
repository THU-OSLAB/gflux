# R0 bootstrap fixtures

C/assembly fixtures are kept here; their Rust coordinator lives in
`gflux-r0/src/boot_tests.rs`, together with the SMP and TLB boot checks.

`user.S`, `notification.S`, and `irq_enable.c` are linked into the real R0
boot image. The parked CPL3 payload participates in Linux worker handoff, so
these are live boot checks, not the host's `cargo test` harness.

Pure Rust policy tests remain in `#[cfg(test)] mod tests` next to their code.
Optional Rust timing instrumentation is in `gflux-r0/src/perf/`; its C payload
lives in `tests/r0/perf/`.
