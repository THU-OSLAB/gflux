#!/usr/bin/env bash
# Run on the test host. Existing image/bundle/backend; never builds or loads modules.
set -euo pipefail

: "${GFLUX_ENV:?path to gflux-env}"
: "${GFLUX_IMAGE:?path to native OCI image with GFLUX_PATH_STATS}"
: "${GFLUX_BUNDLE:?path to OCI bundle running native-path-bench with require-stats}"
: "${GFLUX_HOST_BENCH:?host-linked native-path-bench, NOT Flux libc}"
: "${GFLUX_VIRTIOFSD:?path to virtiofsd}"
iterations=${GFLUX_BENCH_ITERATIONS:-5}
host_cpus=${GFLUX_HOST_CPUS:-2,3,4,5}
host_cpu=${GFLUX_BENCH_HOST_CPU:-3}
backend_cpu=${GFLUX_BACKEND_CPU:-0}
[[ $iterations =~ ^[1-9][0-9]*$ ]] || exit 2
IFS=, read -r -a cpu_list <<<"$host_cpus"
(( ${#cpu_list[@]} >= 2 )) || exit 2
# Guest Linux CPU0 is worker vCPU1, after the sidecar on vCPU0.
[[ ${cpu_list[1]} == "$host_cpu" ]] || { echo 'host baseline must use worker0 physical CPU' >&2; exit 2; }
output=$(mktemp -d "${GFLUX_BENCH_OUTPUT_PARENT:-/tmp}/gflux-native-path.XXXXXX")
printf 'Evidence directory: %s\n' "$output"
{
    date -u +%FT%TZ
    uname -a
    lscpu
    qemu-system-x86_64 --version
    printf 'host_cpus=%s host_baseline_cpu=%s backend_cpu=%s iterations=%s\n' "$host_cpus" "$host_cpu" "$backend_cpu" "$iterations"
    sha256sum "$GFLUX_ENV" "$GFLUX_IMAGE" "$GFLUX_HOST_BENCH" "$GFLUX_BUNDLE/config.json" "$GFLUX_VIRTIOFSD"
} >"$output/metadata.txt"

native_run() {
    sudo -n env PATH=/usr/sbin:/usr/bin:/sbin:/bin timeout --foreground 60s \
        "$GFLUX_ENV" run-bundle --name "gflux-native-bench-$$-$1" \
        --image "$GFLUX_IMAGE" --bundle "$GFLUX_BUNDLE" \
        --backend-cpu "$backend_cpu" --cpus "${#cpu_list[@]}" --memory 256M \
        --accel kvm --host-cpus "$host_cpus" --virtiofsd "$GFLUX_VIRTIOFSD" \
        >"$output/native-$1.log" 2>&1
    grep -Fq '[native-bench] passed:' "$output/native-$1.log"
    grep -Fq 'op=anon-write-fault class=quiet-window' "$output/native-$1.log"
}
host_run() {
    timeout --foreground 60s taskset -c "$host_cpu" "$GFLUX_HOST_BENCH" host-linux \
        >"$output/host-$1.log" 2>&1
    grep -Fq '[native-bench] passed:' "$output/host-$1.log"
    grep -Fq 'counted=0' "$output/host-$1.log"
}
for ((run=1; run<=iterations; run++)); do
    # Serial execution, reversing order each pair to expose order drift.
    if (( run % 2 )); then native_run "$run"; host_run "$run"
    else host_run "$run"; native_run "$run"; fi
    printf 'Completed serial pair %u/%u\n' "$run" "$iterations"
done
grep -h '^BENCH ' "$output"/{native,host}-*.log >"$output/summary.txt"
printf 'Passed %u serial pairs. Raw logs and summaries: %s\n' "$iterations" "$output"
