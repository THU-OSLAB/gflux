#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
iterations=${GFLUX_BENCH_ITERATIONS:-10}
accel=${GFLUX_ACCEL:-kvm}
cpus=${GFLUX_CPUS:-2}
host_cpus=${GFLUX_HOST_CPUS:-}
run_timeout=${GFLUX_RUN_TIMEOUT:-5s}
timeout_exit_status=124

if [[ "$accel" == kvm && -z "$host_cpus" ]]; then
    echo "GFLUX_HOST_CPUS is required for KVM benchmark runs" >&2
    exit 2
fi
if (( cpus < 2 )); then
    echo "GFLUX_CPUS must include one sidecar and at least one ring-3 worker" >&2
    exit 2
fi
if (( iterations < 1 )); then
    echo "GFLUX_BENCH_ITERATIONS must be positive" >&2
    exit 2
fi

log_file=$(mktemp)
trap 'rm -f "$log_file"' EXIT

extract_metric()
{
    local line=$1
    local name=$2
    sed -n "s/.*${name}=\([0-9][0-9]*\).*/\1/p" <<<"$line"
}

printf '%s\n' 'run,host,accel,vcpus,host_cpus,pf_samples,pf_min,pf_mean,pf_max,ipi_samples,ipi_min,ipi_mean,ipi_max'
for ((run = 1; run <= iterations; run++)); do
    set +e
    timeout --foreground "$run_timeout" env \
        GFLUX_ACCEL="$accel" \
        GFLUX_CPUS="$cpus" \
        GFLUX_HOST_CPUS="$host_cpus" \
        "$repo_root/scripts/run-r0.sh" >"$log_file" 2>&1
    status=$?
    set -e
    if [[ $status -ne 0 && $status -ne $timeout_exit_status ]]; then
        cat "$log_file" >&2
        exit "$status"
    fi

    pf_line=$(grep -F -m1 '[gflux-r0] page-fault latency:' "$log_file")
    ipi_line=$(grep -F -m1 '[gflux-r0] ipi latency:' "$log_file")
    grep -Fq '[gflux-r0] boot complete' "$log_file"

    printf '%s,%s,%s,%s,"%s",%s,%s,%s,%s,%s,%s,%s,%s\n' \
        "$run" "$(hostname)" "$accel" "$cpus" "$host_cpus" \
        "$(extract_metric "$pf_line" samples)" \
        "$(extract_metric "$pf_line" min)" \
        "$(extract_metric "$pf_line" mean)" \
        "$(extract_metric "$pf_line" max)" \
        "$(extract_metric "$ipi_line" samples)" \
        "$(extract_metric "$ipi_line" min)" \
        "$(extract_metric "$ipi_line" mean)" \
        "$(extract_metric "$ipi_line" max)"
done
