#!/usr/bin/env bash
# Install an upstream release without importing or rewriting architecture code.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
version=${KERNEL_VERSION:-7.2}
if [[ $version != 7.2 ]]; then
    echo 'The maintained 6.6 baseline is stored in Git; restore kernel/linux-6.6 from this repository.' >&2
    exit 2
fi
source_repo=${1:?Usage: KERNEL_VERSION=7.2 scripts/import-linux.sh UPSTREAM_GIT [REF]}
reference=${2:-v7.2}
destination="$repo_root/kernel/linux-$version"
if [[ -e $destination ]]; then
    echo "Kernel source already exists: $destination" >&2
    exit 1
fi
stage=$(mktemp -d "$repo_root/kernel/.linux-import.XXXXXX")
trap 'rm -rf "$stage"' EXIT
git -C "$source_repo" archive "$reference" | tar -xf - -C "$stage"
python3 - "$stage/Makefile" "$version" <<'PY'
from pathlib import Path
import re
import sys
text = Path(sys.argv[1]).read_text()
major = re.search(r'^VERSION\s*=\s*(\d+)\s*$', text, re.M)[1]
minor = re.search(r'^PATCHLEVEL\s*=\s*(\d+)\s*$', text, re.M)[1]
if major + '.' + minor != sys.argv[2]:
    raise SystemExit('upstream reference does not match KERNEL_VERSION')
PY
if [[ -e $stage/arch/gflux ]]; then
    echo 'Upstream archive unexpectedly contains arch/gflux; refusing to replace shared architecture ownership.' >&2
    exit 2
fi
ln -s ../../arch/gflux "$stage/arch/gflux"
mv "$stage" "$destination"
trap - EXIT
echo "Installed $reference at $destination using kernel/arch/gflux"
