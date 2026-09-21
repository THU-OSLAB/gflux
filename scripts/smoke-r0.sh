#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
log_file=$(mktemp)
trap 'rm -f "$log_file"' EXIT
accel=${GFLUX_ACCEL:-tcg}
cpus=${GFLUX_CPUS:-1}
expected_faults_per_ap=32
default_timeout=5s
if [[ ${GFLUX_EXPECT_R3_LOAD:-0} == 1 || ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 ||
      ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    default_timeout=20s
fi
run_timeout=${GFLUX_RUN_TIMEOUT:-$default_timeout}

set +e
timeout --foreground "$run_timeout" env GFLUX_ACCEL="$accel" GFLUX_CPUS="$cpus" \
    "$repo_root/scripts/run-r0.sh" >"$log_file" 2>&1
status=$?
set -e

if [[ $status -ne 0 && $status -ne 124 ]]; then
    cat "$log_file" >&2
    exit "$status"
fi

cat "$log_file"
if [[ -n ${GFLUX_HOST_CPUS:-} ]]; then
    grep -Fq 'gflux-env: pinned vcpu0' "$log_file"
fi
grep -Fq "[gflux-r0] smp ready: bsp=0 online=$cpus" "$log_file"
grep -Fq '[gflux-r0] mpk ' "$log_file"
grep -Fq '[gflux-r0] address-space switch passed:' "$log_file"
grep -Fq '[gflux-r0] percpu ready: register=gsbase' "$log_file"
grep -Fq '[gflux-r0] sidecar mailbox ready: workers=' "$log_file"
grep -Fq '[gflux-r0] sidecar ready: cpu=0 workers=' "$log_file"
if (( cpus > 1 )); then
    grep -Fq '[gflux-r0] cpu1 online (GS per-CPU, pinned ring3 idle)' "$log_file"
    grep -Fq '[gflux-r0] TLB shootdown passed:' "$log_file"
    grep -Fq '[gflux-r0] cooperative TLB shootdown passed:' "$log_file"
    grep -Fq "[gflux-r0] page-fault delegation passed: aps=$((cpus - 1)) faults_per_ap=$expected_faults_per_ap" "$log_file"
    grep -Fq '[gflux-r0] page-fault latency:' "$log_file"
    grep -Fq '[gflux-r0] MPK return policy passed:' "$log_file"
    grep -Fq '[gflux-r0] ipi self-test passed:' "$log_file"
    grep -Fq '[gflux-r0] ipi latency:' "$log_file"
    grep -Fq '[gflux-r0] pending notification passed:' "$log_file"
    grep -Fq '[gflux-r0] software IRQ enable passed:' "$log_file"
    grep -Fq '[gflux-r0] notification send gate passed:' "$log_file"
fi
grep -Fq '[gflux-r0] boot complete' "$log_file"
if [[ ${GFLUX_EXPECT_R3_LOAD:-0} == 1 || ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 ||
      ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[gflux-r0] Linux ELF loaded:' "$log_file"
    grep -Fq 'copy_and_bss_verified=true' "$log_file"
fi
if [[ ${GFLUX_EXPECT_R3_BOOTSTRAP:-0} == 1 || ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[gflux-r3] guest entry:' "$log_file"
    grep -Fq '[gflux-r0] Linux mm isolation passed:' "$log_file"
    grep -Fq 'Linux version 6.6' "$log_file"
    grep -Fq '[gflux-r0] Linux timer delivery acknowledged:' "$log_file"
    grep -Fq 'Run /init as init process' "$log_file"
    # This gate deliberately proves kernel initialization only, not exec or
    # boot completion. The application gate must also observe userspace output.
    echo 'Linux bootstrap reached init execution attempt (not application success)'
fi
if [[ ${GFLUX_EXPECT_R3_APP:-0} == 1 ]]; then
    grep -Fq '[gflux-init] application entry reached' "$log_file"
fi
