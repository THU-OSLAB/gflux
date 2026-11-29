#!/usr/bin/env bash
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
target=x86_64-unknown-linux-gnu
export GFLUX_INIT_CC=${GFLUX_INIT_CC:-gcc}
entry='-C link-arg=-Wl,-e,gflux_libc_start'
export GFLUX_GLIBC_PREFIX=${GFLUX_GLIBC_PREFIX:-"$repo_root/build/glibc-install"}
export GFLUX_GLIBC_PREFIX=$(cd "$GFLUX_GLIBC_PREFIX" && pwd)
output=${GFLUX_INIT_OUTPUT:-"$repo_root/build/init-x86"}
export GFLUX_INIT_APP_RIGHTS=${GFLUX_INIT_APP_RIGHTS:-4294967267}
RUSTFLAGS="-C target-feature=+crt-static -C relocation-model=static -C link-arg=-Wl,-z,separate-code -C linker=$repo_root/scripts/init-linker.sh $entry" \
    cargo build --manifest-path "$repo_root/Cargo.toml" --release -p gflux-init --target "$target"
mkdir -p "$output"
install -m 0755 "$repo_root/target/$target/release/gflux-init" "$output/init"
echo "Built Rust guest init: $output/init"
