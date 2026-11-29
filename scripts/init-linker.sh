#!/usr/bin/env bash
set -euo pipefail
: "${GFLUX_GLIBC_PREFIX:?build-init.sh must select the patched libc}"
compiler=${GFLUX_INIT_CC:-gcc}
prefix=$GFLUX_GLIBC_PREFIX
# Keep the target's CRT and libc together; host startup objects may require
# glibc entry points absent from the guest runtime build.
exec "$compiler" -nostdlib -static -no-pie -L"$prefix/lib" \
    "$prefix/lib/crt1.o" "$prefix/lib/crti.o" \
    "$("$compiler" -print-file-name=crtbeginT.o)" \
    "$@" -Wl,--start-group "$prefix/lib/libc.a" -lgcc -lgcc_eh -Wl,--end-group \
    "$("$compiler" -print-file-name=crtend.o)" "$prefix/lib/crtn.o"
