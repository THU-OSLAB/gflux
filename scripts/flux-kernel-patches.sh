#!/usr/bin/env bash
# Use the same transaction engine and source lock as the guest port.
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
mode=${1:-check}
if (($#)); then
    shift
fi
expect=applied
case "$mode" in
    check|manifest|apply) expect=base ;;
    run|reverse) ;;
    *)
        echo 'Usage: scripts/flux-kernel-patches.sh check|manifest|apply|reverse|run [-- COMMAND...]' >&2
        exit 2
        ;;
esac
exec python3 "$repo_root/scripts/linux-patches.py" \
    --source "$repo_root/linux" \
    --patch-dir "$repo_root/patches/flux-linux" \
    --cwd "$repo_root" --expect "$expect" "$mode" "$@"
