#!/usr/bin/env bash
# Whole production R3 IPI path, including return to an interrupted R3 thread.
set -euo pipefail
: "${GFLUX_ENV:?path to gflux-manager}"
: "${GFLUX_IMAGE:?R0+R3 ISO built with CONFIG_GFLUX_IPI_BENCH=y}"
iterations=${GFLUX_BENCH_ITERATIONS:-3}
timeout_seconds=${GFLUX_BENCH_TIMEOUT_SECONDS:-6}
host_cpus=${GFLUX_HOST_CPUS:-2,3,4,5}
[[ $iterations =~ ^[1-9][0-9]*$ && $timeout_seconds =~ ^[1-9][0-9]*$ ]] || exit 2
IFS=, read -r -a cpus <<<"$host_cpus"
(( ${#cpus[@]} >= 3 && ${#cpus[@]} <= 16 )) || exit 2
declare -A physical_cores=()
for cpu in "${cpus[@]:1}"; do
    [[ $cpu =~ ^[0-9]+$ ]] || exit 2
    core=$(lscpu -p=CPU,CORE,SOCKET | awk -F, -v cpu="$cpu" '$1 == cpu {print $2 ":" $3; exit}')
    [[ -n $core && ! ${physical_cores[$core]+present} ]] || {
        echo 'R3 CPUs must use distinct physical cores' >&2; exit 2;
    }
    physical_cores[$core]=1
done
active_qemu() { ps -eo comm= | awk '$1 ~ /^qemu-system/ {print}'; }
[[ -z $(active_qemu) ]] || { echo 'another QEMU is active' >&2; exit 1; }
output=$(mktemp -d "${GFLUX_BENCH_OUTPUT_PARENT:-/tmp}/linux-ipi.XXXXXXXX")
{
    date -u +%FT%TZ
    uname -a
    lscpu
    ps -eo pid,comm,psr,pcpu
    for parameter in enable_apicv enable_ipiv; do
        parameter_file="/sys/module/kvm_intel/parameters/$parameter"
        if [[ -r $parameter_file ]]; then
            printf '%s=' "$parameter"
            cat "$parameter_file"
        fi
    done
    printf 'host_cpus=%s iterations=%s\n' "$host_cpus" "$iterations"
    sha256sum "$GFLUX_ENV" "$GFLUX_IMAGE" "${BASH_SOURCE[0]}"
} >"$output/metadata.txt"
printf 'Evidence directory: %s\n' "$output"
for ((run=1; run<=iterations; run++)); do
    [[ -z $(active_qemu) ]] || exit 1
    log="$output/run-$run.log"
    set +e
    sudo -n taskset -c "${GFLUX_BACKEND_CPUS:-0-3}" timeout --foreground "${timeout_seconds}s" "$GFLUX_ENV" run-monitor \
        --name "linux-ipi-$$-$run" --image "$GFLUX_IMAGE" \
        --cpus "${#cpus[@]}" --memory 2G --accel kvm --host-cpus "$host_cpus" >"$log" 2>&1 </dev/null
    result=$?
    set -e
    if [[ $result != 124 ]] ||
       ! rg -Fq 'gflux R3 IPI benchmark: sender=0 receiver=1 ' "$log" ||
       ! rg -Fq 'gflux R3 IPI benchmark passed: production_return=1 cross_cpu=1' "$log" ||
       rg -q 'Kernel panic|BUG:|\[gflux-monitor\] (fatal|panic)' "$log"; then
        echo "R3 IPI run failed: $log (exit=$result)" >&2; exit 1;
    fi
    printf 'Completed R3 cross-core run %u/%u\n' "$run" "$iterations"
done
rg 'gflux R3 IPI:' "$output"/run-*.log >"$output/summary.txt"
printf 'Summary: %s/summary.txt\n' "$output"
