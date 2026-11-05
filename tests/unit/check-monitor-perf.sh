#!/usr/bin/env bash
# Link every diagnostic configuration; checking Rust alone misses assembly/C
# feature-gate mistakes. Run on the build host, not the local editing machine.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$repo_root"
target_dir=${CARGO_TARGET_DIR:-"$repo_root/target"}
binary="$target_dir/x86_64-unknown-none/release/gflux-backend-monitor"
build=(cargo build -p gflux-backend-monitor --release --target x86_64-unknown-none --no-default-features)
# Each diagnostic links alone and in the useful two-feature combinations.
# Also link all probes together within the supervisor image window.
for features in '' boot-profile trusted-checks ipi-bench ipi-path-probe exception-probe \
    trusted-checks,exception-probe ipi-bench,ipi-path-probe \
    ipi-bench,exception-probe ipi-path-probe,exception-probe \
    ipi-bench,ipi-path-probe,exception-probe; do
    extra=()
    [[ -z $features ]] || extra=(--features "$features")
    "${build[@]}" "${extra[@]}"
    symbols=$(nm -C "$binary")
    if [[ $features == *ipi-bench* ]]; then
        rg -q 'gflux_ipi_bench_probe$' <<<"$symbols"
        rg -q 'gflux_ipi_bench_t0$' <<<"$symbols"
    elif rg -q 'gflux_ipi_bench_' <<<"$symbols"; then
        echo 'IPI benchmark leaked into a non-benchmark image' >&2
        exit 1
    fi
    for probe in ipi_path exception; do
        feature=exception-probe
        [[ $probe != ipi_path ]] || feature=ipi-path-probe
        if [[ $features == *"$feature"* ]]; then
            rg -q "::perf::$probe::PROBE$" <<<"$symbols"
        elif rg -q "::perf::$probe::PROBE$" <<<"$symbols"; then
            echo "$probe state leaked into a disabled image" >&2
            exit 1
        fi
    done
    if [[ $features == *boot-profile* ]]; then
        rg -q '::boot::profile::EVENTS$' <<<"$symbols"
    elif rg -q '::boot::profile::EVENTS$' <<<"$symbols"; then
        echo 'boot-profile records leaked into a disabled image' >&2
        exit 1
    fi
    if rg -q 'gflux_(raw_|direct_)'  <<<"$symbols"; then
        echo 'retired IPI implementation remains linked' >&2
        exit 1
    fi
    printf 'R0 diagnostic link/isolation passed: %s\n' "${features:-default}"
done
# Do not leave an instrumented binary as the ordinary build output.
"${build[@]}"
