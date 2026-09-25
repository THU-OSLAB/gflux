#!/usr/bin/env bash
# Cross-physical-core notification or raw R0 IPI. No Linux/Flux module.
set -euo pipefail

: "${GFLUX_ENV:?path to gflux-env}"
: "${GFLUX_IMAGE:?R0-only ISO built with the selected benchmark feature}"

kind=${GFLUX_BENCH_KIND:-direct}
case "$kind" in
    direct|raw) ;;
    *) echo 'GFLUX_BENCH_KIND must be direct or raw' >&2; exit 2 ;;
esac

iterations=${GFLUX_BENCH_ITERATIONS:-3}
timeout_seconds=${GFLUX_BENCH_TIMEOUT_SECONDS:-5}
host_cpus=${GFLUX_HOST_CPUS:-2,3,4,5}
backend_cpu=${GFLUX_BACKEND_CPU:-0}
memory=${GFLUX_BENCH_MEMORY:-1G}
[[ $iterations =~ ^[1-9][0-9]*$ && $timeout_seconds =~ ^[1-9][0-9]*$ ]] || exit 2
IFS=, read -r -a cpus <<<"$host_cpus"
(( ${#cpus[@]} >= 3 && ${#cpus[@]} <= 16 )) || {
    echo 'sidecar plus two different workers required' >&2
    exit 2
}

core_of() {
    lscpu -p=CPU,CORE,SOCKET | awk -F, -v cpu="$1" '$1 == cpu { print $2 ":" $3; exit }'
}
sender_core=$(core_of "${cpus[1]}")
receiver_core=$(core_of "${cpus[2]}")
[[ -n $sender_core && -n $receiver_core && $sender_core != "$receiver_core" ]] || {
    echo 'sender vCPU1 and receiver vCPU2 must use different physical cores' >&2
    exit 2
}

active_kvm_users() {
    ps -eo pid=,comm=,args= | awk '$2 ~ /^qemu-system-x86/ { print }'
}
if [[ -n $(active_kvm_users) ]]; then
    echo 'other QEMU users are active; refusing uncontended timing' >&2
    active_kvm_users >&2
    exit 1
fi

output=$(mktemp -d "${GFLUX_BENCH_OUTPUT_PARENT:-/tmp}/gflux-$kind-ipi.XXXXXXXX")
{
    date -u +%FT%TZ
    uname -a
    lscpu
    printf 'host_cpus=%s sender_host_cpu=%s sender_core=%s receiver_host_cpu=%s receiver_core=%s backend_cpu=%s memory=%s iterations=%s\n' \
        "$host_cpus" "${cpus[1]}" "$sender_core" "${cpus[2]}" "$receiver_core" \
        "$backend_cpu" "$memory" "$iterations"
    sha256sum "$GFLUX_ENV" "$GFLUX_IMAGE" "${BASH_SOURCE[0]}"
} >"$output/metadata.txt"
printf 'Evidence directory: %s\n' "$output"

for ((run = 1; run <= iterations; run++)); do
    if [[ -n $(active_kvm_users) ]]; then
        echo 'another QEMU started during the benchmark' >&2
        active_kvm_users >&2
        exit 1
    fi
    log="$output/run-$run.log"
    set +e
    sudo -n taskset -c "$backend_cpu" timeout --foreground "${timeout_seconds}s" "$GFLUX_ENV" run-r0 \
        --name "gflux-$kind-$$-$run" --image "$GFLUX_IMAGE" \
        --cpus "${#cpus[@]}" --memory "$memory" --accel kvm \
        --host-cpus "$host_cpus" >"$log" 2>&1 </dev/null
    status=$?
    set -e
    if [[ $status -ne 124 ]] ||
       ! rg -Fq "[gflux-r0] $kind IPI benchmark passed:" "$log" ||
       ! rg -Fq '[gflux-r0] boot complete' "$log" ||
       rg -q 'panic:|fatal page fault' "$log"; then
        echo "$kind IPI run $run failed (exit=$status): $log" >&2
        exit 1
    fi
    printf 'Completed cross-core run %u/%u\n' "$run" "$iterations"
done

if [[ -n $(active_kvm_users) ]]; then
    echo 'another QEMU is active after the benchmark' >&2
    active_kvm_users >&2
    exit 1
fi
rg "^\[gflux-r0\] $kind IPI:" "$output"/run-*.log >"$output/summary.txt"
printf 'Passed %u runs. Summary: %s/summary.txt\n' "$iterations" "$output"
