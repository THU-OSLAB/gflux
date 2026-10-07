#!/usr/bin/env bash
# Export a Docker image as an OCI bundle and run it under gFlux.
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
host=${GFLUX_PLAYGROUND_HOST:-tiankaifu@100.100.0.18}
state=${GFLUX_PLAYGROUND_DIR:-/mnt/u/tiankaifu/gflux-docker-playground}
if [[ ${1:-} == --on-host ]]; then
    shift
    exec sudo -n python3 "$root/scripts/playground-docker.py" --state "$state" "$@"
fi
if [[ ${1:-} == --help || ${1:-} == -h ]]; then
    exec python3 "$root/scripts/playground-docker.py" --help
fi
printf -v remote_dir '%q' "$state/scripts"
ssh "$host" "mkdir -p $remote_dir"
scp -q "$root/scripts/playground-docker.py" "$host:$state/scripts/playground-docker.py"
printf -v command '%q ' sudo -n python3 "$state/scripts/playground-docker.py" --state "$state" "$@"
if [[ -t 0 && -t 1 ]]; then
    exec ssh -tt "$host" "$command"
fi
exec ssh "$host" "$command"
