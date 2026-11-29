#!/usr/bin/env bash
set -euo pipefail

repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source_dir="$repo_root/third-party/glibc"
output=${GFLUX_GLIBC_OUTPUT:-"$repo_root/build/glibc"}
prefix=${GFLUX_GLIBC_PREFIX:-"$repo_root/build/glibc-install"}
compiler=${GFLUX_LIBC_CC:-gcc}

if [[ ! -f "$source_dir/configure" ]]; then
    echo "Initialize the gflux glibc dependency: git submodule update --init third-party/glibc" >&2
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

# This libc calls the gflux gates at 0x100000/0x100008. Never run its
# executables (including install-time ldconfig) on the build host.
unset LD_LIBRARY_PATH
cd "$output"
# Compile standard guest paths; the host installation directory is staging only.
if [[ ! -f config.status ]] || ! grep -Fxq 'prefix = /usr' config.make; then
    CC="$compiler" CFLAGS='-U_FORTIFY_SOURCE -O3' "$source_dir/configure" \
        --prefix=/usr --libdir=/lib/x86_64-linux-gnu --sysconfdir=/etc \
        --build="$("$source_dir/scripts/config.guess")" \
        --host=x86_64-gflux-linux-gnu
fi
make -j "${GFLUX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN)}"
make -j "${GFLUX_BUILD_JOBS:-$(getconf _NPROCESSORS_ONLN)}" install \
    cross-compiling=yes DESTDIR="$prefix/.sysroot"
# Keep the SDK's flat lib/include interface while the loader retains guest paths.
mkdir -p "$prefix/lib" "$prefix/include"
for directory in lib64 lib/x86_64-linux-gnu usr/lib64 usr/lib; do
    if [[ -d "$prefix/.sysroot/$directory" ]]; then
        cp -a "$prefix/.sysroot/$directory/." "$prefix/lib/"
    fi
done
cp -a "$prefix/.sysroot/usr/include/." "$prefix/include/"
echo "Built gflux glibc: $prefix (guest use only)"
