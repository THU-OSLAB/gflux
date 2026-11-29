#!/usr/bin/env bash
# Use the same transaction engine and source lock as the guest port.
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
mode=${1:-check}
if (($#)); then
    shift
fi
expect=applied
case "$mode" in
    check|manifest|apply) expect=base ;;
    run|reverse) ;;
    *)
        echo 'Usage: scripts/gflux-kernel-patches.sh check|manifest|apply|reverse|run [-- COMMAND...]' >&2
        exit 2
        ;;
esac
exec python3 "$repo_root/scripts/linux-patches.py" \
    --source "$GFLUX_LINUX_SOURCE" \
    --patch-dir "$GFLUX_KERNEL_PATCHES/linux" \
    --cwd "$repo_root" --expect "$expect" "$mode" "$@"
