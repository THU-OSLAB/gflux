#!/usr/bin/env bash
# Run on the test host. Existing image/bundle/backend; never builds or loads modules.
set -euo pipefail

: "${GFLUX_ENV:?path to gflux-env}"
: "${GFLUX_IMAGE:?path to native OCI image}"
: "${GFLUX_BUNDLE:?path to OCI benchmark bundle}"
: "${GFLUX_HOST_BENCH:?host-linked native-path-bench, NOT Flux libc}"
: "${GFLUX_VIRTIOFSD:?path to virtiofsd}"
iterations=${GFLUX_BENCH_ITERATIONS:-5}
host_cpus=${GFLUX_HOST_CPUS:-2,3,4,5}
host_cpu=${GFLUX_BENCH_HOST_CPU:-3}
backend_cpu=${GFLUX_BACKEND_CPU:-0}
memory=${GFLUX_BENCH_MEMORY:-256M}
suite=${GFLUX_BENCH_SUITE:-path}
require_stats=${GFLUX_BENCH_REQUIRE_STATS:-1}
host_runtime=${GFLUX_HOST_RUNTIME:-}
expected_khz=${GFLUX_BENCH_FREQ_KHZ:-}
host_command=("$GFLUX_HOST_BENCH" host-linux)
if [[ -n $host_runtime ]]; then
    [[ -x $host_runtime/ld-linux-x86-64.so.2 && -f $host_runtime/libc.so.6 ]] || exit 2
    host_command=("$host_runtime/ld-linux-x86-64.so.2" --library-path "$host_runtime" "${host_command[@]}")
fi
[[ $require_stats == 0 || $require_stats == 1 ]] || exit 2
[[ $iterations =~ ^[1-9][0-9]*$ ]] || exit 2
IFS=, read -r -a cpu_list <<<"$host_cpus"
(( ${#cpu_list[@]} >= 2 )) || exit 2
# Guest Linux CPU0 is worker vCPU1, after the sidecar on vCPU0.
[[ ${cpu_list[1]} == "$host_cpu" ]] || { echo 'host baseline must use worker0 physical CPU' >&2; exit 2; }
check_frequency() {
    [[ -n $expected_khz ]] || return 0
    for cpu in "${cpu_list[@]}" "$backend_cpu"; do
        for bound in scaling_min_freq scaling_max_freq; do
            file="/sys/devices/system/cpu/cpu$cpu/cpufreq/$bound"
            [[ -r $file && $(< "$file") == "$expected_khz" ]] || {
                echo "CPU $cpu $bound is not locked to $expected_khz kHz" >&2
                exit 1
            }
        done
    done
}
check_frequency
case $suite in
    path) marker='[native-bench] passed:'; prefix=BENCH; native_proof='op=anon-write-fault class=quiet-window'; baseline_cpus=$host_cpu ;;
    smp)
        (( ${#cpu_list[@]} >= 3 )) || exit 2
        marker='[native-smp-bench] passed:'; prefix=SMPBENCH; native_proof='op=pthread-signal-roundtrip'
        baseline_cpus="$host_cpu,${cpu_list[2]}"
        ;;
    fork)
        marker='[native-fork-bench] passed:'; prefix=FORKBENCH; native_proof='samples=128'
        baseline_cpus=$host_cpu
        ;;
    ipi)
        (( ${#cpu_list[@]} >= 3 )) || exit 2
        marker='[native-ipi-breakdown] passed:'; prefix=IPIBENCH; native_proof='stage=send-to-observed'
        baseline_cpus="$host_cpu,${cpu_list[2]}"
        ;;
    *) echo 'GFLUX_BENCH_SUITE must be path, smp, fork or ipi' >&2; exit 2 ;;
esac
if [[ $suite == path && $require_stats == 0 ]]; then
    native_proof='op=anon-write-fault class=all'
fi
output=$(mktemp -d "${GFLUX_BENCH_OUTPUT_PARENT:-/tmp}/gflux-native-path.XXXXXX")
printf 'Evidence directory: %s\n' "$output"
{
    date -u +%FT%TZ
    uname -a
    lscpu
    qemu-system-x86_64 --version
    printf 'host_cpus=%s host_baseline_cpu=%s backend_cpu=%s memory=%s iterations=%s\n' "$host_cpus" "$host_cpu" "$backend_cpu" "$memory" "$iterations"
    printf 'suite=%s baseline_affinity=%s\n' "$suite" "$baseline_cpus"
    printf 'require_stats=%s\n' "$require_stats"
    printf 'expected_frequency_khz=%s\n' "${expected_khz:-not-enforced}"
    for cpu in "${cpu_list[@]}" "$backend_cpu"; do
        for setting in scaling_driver scaling_governor scaling_min_freq scaling_max_freq scaling_cur_freq; do
            file="/sys/devices/system/cpu/cpu$cpu/cpufreq/$setting"
            [[ ! -r $file ]] || printf 'cpu=%s %s=%s\n' "$cpu" "$setting" "$(< "$file")"
        done
    done
    if [[ -r /sys/devices/system/cpu/intel_pstate/no_turbo ]]; then
        printf 'no_turbo=%s\n' "$(< /sys/devices/system/cpu/intel_pstate/no_turbo)"
    fi
    sha256sum "$GFLUX_ENV" "$GFLUX_IMAGE" "$GFLUX_HOST_BENCH" "$GFLUX_BUNDLE/config.json" "$GFLUX_VIRTIOFSD"
    if [[ -n $host_runtime ]]; then
        sha256sum "$host_runtime/ld-linux-x86-64.so.2" "$host_runtime/libc.so.6"
    fi
} >"$output/metadata.txt"

native_run() {
    check_frequency
    sudo -n env PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin TMPDIR="${TMPDIR:-/tmp}" timeout --foreground 60s \
        "$GFLUX_ENV" run-bundle --name "gflux-native-bench-$$-$1" \
        --image "$GFLUX_IMAGE" --bundle "$GFLUX_BUNDLE" \
        --backend-cpu "$backend_cpu" --cpus "${#cpu_list[@]}" --memory "$memory" \
        --accel kvm --host-cpus "$host_cpus" --virtiofsd "$GFLUX_VIRTIOFSD" \
        >"$output/native-$1.log" 2>&1
    grep -Fq "$marker" "$output/native-$1.log"
    grep -Fq "$native_proof" "$output/native-$1.log"
    if [[ $suite != ipi ]]; then
        grep -Eq "^$prefix .* counted=$require_stats " "$output/native-$1.log"
    fi
}
host_run() {
    check_frequency
    LD_BIND_NOW=1 timeout --foreground 60s taskset -c "$baseline_cpus" "${host_command[@]}" \
        >"$output/host-$1.log" 2>&1
    grep -Fq "$marker" "$output/host-$1.log"
    if [[ $suite != ipi ]]; then
        grep -Fq 'counted=0' "$output/host-$1.log"
    fi
}
for ((run=1; run<=iterations; run++)); do
    # Serial execution, reversing order each pair to expose order drift.
    if (( run % 2 )); then native_run "$run"; host_run "$run"
    else host_run "$run"; native_run "$run"; fi
    printf 'Completed serial pair %u/%u\n' "$run" "$iterations"
done
grep -h "^$prefix " "$output"/{native,host}-*.log >"$output/summary.txt"
printf 'Passed %u serial pairs. Raw logs and summaries: %s\n' "$iterations" "$output"
