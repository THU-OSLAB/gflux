#!/usr/bin/env bash
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
compiler=${GFLUX_LIBC_CC:-musl-gcc}
output=${GFLUX_LIBC_ROOTFS:-"$repo_root/build/libc-rootfs"}
if ! command -v "$compiler" >/dev/null; then
    echo "missing libc compiler: $compiler (install musl-tools or set GFLUX_LIBC_CC)" >&2
    exit 1
fi
mkdir -p "$output"
"$compiler" -static -O2 -pthread -fno-pie -no-pie -Wall -Wextra -Werror \
    "$repo_root/scripts/fixtures/linux-libc-init.c" -o "$output/init"
echo "Built static libc init: $output/init"
