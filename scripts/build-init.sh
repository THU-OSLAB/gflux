#!/usr/bin/env bash
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
arch=${GFLUX_ARCH:-x86}
case "$arch" in
    x86)
        target=x86_64-unknown-linux-gnu
        export GFLUX_INIT_CC=${GFLUX_INIT_CC:-gcc}
        entry='-C link-arg=-Wl,-e,gflux_libc_start'
        default_prefix="$repo_root/build/glibc-install"
        default_rights=4294967267
        ;;
    riscv)
        target=riscv64gc-unknown-linux-gnu
        export GFLUX_INIT_CC=${GFLUX_INIT_CC:-riscv64-linux-gnu-gcc}
        entry='-C link-arg=-Wl,--no-relax'
        default_prefix="$repo_root/third-party/install-riscv/opt/flux-libc"
        default_rights=132
        ;;
    *) echo "unsupported GFLUX_ARCH=$arch" >&2; exit 2 ;;
esac
export GFLUX_GLIBC_PREFIX=${GFLUX_GLIBC_PREFIX:-"$default_prefix"}
export GFLUX_GLIBC_PREFIX=$(cd "$GFLUX_GLIBC_PREFIX" && pwd)
output=${GFLUX_INIT_OUTPUT:-"$repo_root/build/init-$arch"}
export GFLUX_INIT_APP_RIGHTS=${GFLUX_INIT_APP_RIGHTS:-$default_rights}
RUSTFLAGS="-C target-feature=+crt-static -C relocation-model=static -C link-arg=-Wl,-z,separate-code -C linker=$repo_root/scripts/init-linker.sh $entry" \
    cargo build --manifest-path "$repo_root/Cargo.toml" --release -p gflux-init --target "$target"
mkdir -p "$output"
install -m 0755 "$repo_root/target/$target/release/gflux-init" "$output/init"
echo "Built Rust LibOS init: $output/init"
