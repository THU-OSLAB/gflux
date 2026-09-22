#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_dir="$repo_root/third-party/glibc"
output=${GFLUX_GLIBC_OUTPUT:-"$repo_root/build/glibc"}
prefix=${GFLUX_GLIBC_PREFIX:-"$repo_root/build/glibc-install"}
compiler=${GFLUX_LIBC_CC:-gcc}

if [[ ! -f "$source_dir/configure" ]]; then
    echo "Initialize the Flux glibc dependency: git submodule update --init third-party/glibc" >&2
    exit 1
fi
mkdir -p "$output" "$prefix"
output=$(cd "$output" && pwd)
prefix=$(cd "$prefix" && pwd)
if [[ "$output" == "$source_dir" || "$output" == "$source_dir/"* ||
      "$prefix" == "$source_dir" || "$prefix" == "$source_dir/"* ]]; then
    echo "Build and install glibc outside its submodule." >&2
    exit 1
fi

# This libc calls the Flux gates at 0x100000/0x100008. Never run its
# executables (including install-time ldconfig) on the build host.
unset LD_LIBRARY_PATH
cd "$output"
if [[ ! -f config.status ]]; then
    CC="$compiler" CFLAGS='-U_FORTIFY_SOURCE -O3' "$source_dir/configure" \
        --prefix="$prefix" --libdir="$prefix/lib" \
        --build="$("$source_dir/scripts/config.guess")" \
        --host=x86_64-gflux-linux-gnu
fi
make -j "${GFLUX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
make -j "${GFLUX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN)}" install cross-compiling=yes
echo "Built Flux glibc: $prefix (guest use only)"
