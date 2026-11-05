#!/usr/bin/env bash
# Build the application libc; the Linux host runtime keeps its native libc.
set -euo pipefail

flux_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_dir=${GLIBC_SOURCE_DIR:-$flux_root/third-party/glibc}
build_dir=${GLIBC_BUILD_DIR:-$flux_root/build/glibc-riscv}
staging_dir=${GLIBC_DESTDIR:-$flux_root/third-party/install-riscv}
install_prefix=${GLIBC_PREFIX:-/opt/flux-libc}
cross_prefix=${CROSS_COMPILE:-riscv64-linux-gnu-}
compiler=${cross_prefix}gcc
jobs=${JOBS:-8}

if [[ ! -f "$source_dir/configure" ]]; then
	printf 'Initialize third-party/glibc before building the RV64 libc.\n' >&2
	exit 1
fi
host=$($compiler -dumpmachine)
case "$host" in
	riscv64-*) ;;
	*) printf 'Expected an RV64 cross compiler, got %s\n' "$host" >&2; exit 1 ;;
esac
build=$(gcc -dumpmachine)
mkdir -p "$build_dir" "$staging_dir"
build_dir=$(cd "$build_dir" && pwd)
staging_dir=$(cd "$staging_dir" && pwd)
source_dir=$(cd "$source_dir" && pwd)

# Keep generated headers and objects outside the submodule's source tree.
cd "$build_dir"
CC=$compiler CXX=${cross_prefix}g++ "$source_dir/configure" --host="$host" --build="$build" \
	--prefix="$install_prefix" --enable-kernel=5.4 --disable-werror \
	CFLAGS="${GLIBC_CFLAGS:--U_FORTIFY_SOURCE -O3 -g -march=rv64gc -mabi=lp64d}"
make -j"$jobs"
make -j"$jobs" install cross-compiling=yes install_root="$staging_dir"
printf 'RV64 application libc installed at %s%s\n' "$staging_dir" "$install_prefix"
