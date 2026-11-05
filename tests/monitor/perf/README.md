# R0 benchmark payload

`ipi.c` is the freestanding CPL3 payload for the `ipi-bench` Cargo feature.
The Rust controller and optional timing probes live in `backends/monitor/src/perf/`.
Run the cross-core harness through `tests/bench/bench-ipi.sh`.
