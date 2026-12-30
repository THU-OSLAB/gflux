#!/usr/bin/env bash
# Install an upstream release without importing or rewriting architecture code.
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_repo=${1:?Usage: scripts/import-linux.sh UPSTREAM_GIT [REF]}
port_json="$repo_root/guest/patches/port.json"
pinned_tag=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["upstream_tag"])' "$port_json")
reference=${2:-$pinned_tag}
destination="$repo_root/guest/linux"
if [[ -e $destination ]]; then
    echo "Kernel source already exists: $destination" >&2
    exit 1
fi
stage=$(mktemp -d "$repo_root/guest/.linux-import.XXXXXX")
trap 'rm -rf "$stage"' EXIT
git -C "$source_repo" archive "$reference" | tar -xf - -C "$stage"
python3 - "$stage/Makefile" "$pinned_tag" <<'PY'
from pathlib import Path
import re
import sys

text = Path(sys.argv[1]).read_text()
tag = sys.argv[2]
expected = re.fullmatch(r"v(\d+)\.(\d+)(?:\.\d+)?", tag)
if not expected:
    raise SystemExit(f"unsupported upstream_tag in port.json: {tag!r}")
major = re.search(r"^VERSION\s*=\s*(\d+)\s*$", text, re.M)
minor = re.search(r"^PATCHLEVEL\s*=\s*(\d+)\s*$", text, re.M)
if not major or not minor or (major[1], minor[1]) != expected.groups():
    raise SystemExit(f"upstream reference is not Linux {expected[1]}.{expected[2]} ({tag})")
PY
if [[ -e $stage/arch/gflux ]]; then
    echo 'Upstream archive unexpectedly contains arch/gflux; refusing to replace shared architecture ownership.' >&2
    exit 2
fi
ln -s ../../arch/gflux "$stage/arch/gflux"
mv "$stage" "$destination"
trap - EXIT
echo "Installed $reference at $destination using guest/arch/gflux"
