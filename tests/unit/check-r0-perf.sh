#!/usr/bin/env bash
# Link every diagnostic configuration; checking Rust alone misses assembly/C
# feature-gate mistakes. Run on the build host, not the local editing machine.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$repo_root"
target_dir=${CARGO_TARGET_DIR:-"$repo_root/target"}
binary="$target_dir/x86_64-unknown-none/release/gflux-r0"
build=(cargo build -p gflux-r0 --release --target x86_64-unknown-none --no-default-features)
# Each diagnostic links alone and in the useful two-feature combinations.
# The three probes together exceed the fixed 2 MiB R0 image window.
for features in '' trusted-checks ipi-bench ipi-path-probe exception-probe \
    trusted-checks,exception-probe ipi-bench,ipi-path-probe \
    ipi-bench,exception-probe ipi-path-probe,exception-probe; do
    extra=()
    [[ -z $features ]] || extra=(--features "$features")
    if [[ $features == ipi-path-probe,exception-probe ]]; then
        # This combined diagnostic is not a timing image. Size optimization
        # keeps both probes linked within R0's fixed 2 MiB physical window.
        CARGO_PROFILE_RELEASE_OPT_LEVEL=z "${build[@]}" "${extra[@]}"
    else
        "${build[@]}" "${extra[@]}"
    fi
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
    if rg -q 'gflux_(raw_|direct_)' <<<"$symbols"; then
        echo 'retired IPI implementation remains linked' >&2
        exit 1
    fi
    printf 'R0 diagnostic link/isolation passed: %s\n' "${features:-default}"
done
# Do not leave an instrumented binary as the ordinary build output.
"${build[@]}"
