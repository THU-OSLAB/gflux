#!/usr/bin/env bash
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
target=x86_64-unknown-linux-gnu
output=${GFLUX_INIT_OUTPUT:-"$repo_root/build/init-x86"}
RUSTFLAGS="-C target-feature=+crt-static -C relocation-model=static" \
    cargo build --manifest-path "$repo_root/Cargo.toml" --release -p gflux-init --target "$target"
mkdir -p "$output"
install -m 0755 "$repo_root/target/$target/release/gflux-init" "$output/init"
echo "Built Rust guest init: $output/init"
