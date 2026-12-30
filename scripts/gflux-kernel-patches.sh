#!/usr/bin/env bash
# Run guest Linux patch operations under the shared transaction engine and lock.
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
        echo 'Usage: scripts/gflux-kernel-patches.sh check|manifest|apply|reverse|run [-- COMMAND...]' >&2
        exit 2
        ;;
esac
exec python3 "$repo_root/scripts/linux-patches.py" \
    --cwd "$repo_root" --expect "$expect" "$mode" "$@"
