#!/usr/bin/env bash
# Isolated 17-vCPU experiment: 16 Linux CPUs plus one sidecar. Not a mainline
# capacity change. Freeze R3 for an R0 experiment, or R0 for an R3 experiment.
set -euo pipefail
: "${GFLUX_ENV:?path to gflux-manager}"
: "${GFLUX_BASELINE_IMAGE:?baseline ISO}"
: "${GFLUX_CANDIDATE_IMAGE:?candidate ISO}"
: "${GFLUX_HOST_CPUS:?sidecar CPU followed by 16 distinct physical workload CPUs}"
layer=${GFLUX_AB_LAYER:-r0}
case "$layer" in
    r0) frozen=r3 ;;
    r3) frozen=r0 ;;
    *) echo 'GFLUX_AB_LAYER must be r0 or r3' >&2; exit 2 ;;
esac
output=$(mktemp -d "${GFLUX_BENCH_OUTPUT_PARENT:-/tmp}/gflux-schbench-ab.XXXXXXXX")
echo "Evidence directory: $output"
IFS=, read -r -a cpus <<<"$GFLUX_HOST_CPUS"
(( ${#cpus[@]} == 17 ))
declare -A seen
for cpu in "${cpus[@]}"; do
    core=$(lscpu -p=CPU,CORE,SOCKET | awk -F, -v cpu="$cpu" '$1 == cpu { print $2 ":" $3; exit }')
    [[ -n $core && -z ${seen[$core]:-} ]]
    seen[$core]=1
done
images=("$GFLUX_BASELINE_IMAGE" "$GFLUX_CANDIDATE_IMAGE")
for variant in 0 1; do
    xorriso -osirrox on -indev "${images[$variant]}" \
        -extract /boot/gflux-monitor "$output/r0-$variant.elf" \
        -extract /boot/gflux.elf "$output/r3-$variant.elf" \
        >"$output/extract-$variant.log" 2>&1
done
cmp -s "$output/$frozen-0.elf" "$output/$frozen-1.elf" || {
    echo "$frozen images differ: not an isolated $layer A/B" >&2; exit 1;
}
if cmp -s "$output/$layer-0.elf" "$output/$layer-1.elf"; then
    echo "$layer images identical: refusing a stale-artifact A/B" >&2; exit 1
fi
{
    date -Is
    uname -a
    lscpu
    echo "host_cpus=$GFLUX_HOST_CPUS"
    echo "changed_layer=$layer frozen_layer=$frozen"
    sha256sum "${images[@]}" "$output"/*.elf "$GFLUX_ENV" "${BASH_SOURCE[0]}"
} >"$output/metadata.txt"
for pair in 1 2 3; do
    order=(0 1)
    (( pair == 2 )) && order=(1 0)
    for variant in "${order[@]}"; do
        if ps -eo comm= | grep -q '^qemu-system'; then
            echo 'another QEMU is active; refusing a contended run' >&2; exit 1
        fi
        label=baseline
        (( variant == 1 )) && label=candidate
        log="$output/$label-$pair.log"
        set +e
        sudo -n taskset -c "${GFLUX_BACKEND_CPUS:-0-3}" timeout --foreground 45s \
            "$GFLUX_ENV" run-monitor --name "schbench-$label-$$-$pair" \
            --image "${images[$variant]}" --cpus 17 --memory 2G --accel kvm \
            --host-cpus "$GFLUX_HOST_CPUS" >"$log" 2>&1 </dev/null
        run_rc=$?
        set -e
        [[ $run_rc == 124 ]]
        grep -Fq '[gflux-schbench] start: linux_cpus=16' "$log"
        grep -Fq '[gflux-schbench] complete: status=0' "$log"
        ! grep -Eq 'panic:|affinity.*failed' "$log"
        echo "Completed $label pair $pair"
    done
done
echo "Matched $layer A/B complete: $output"
