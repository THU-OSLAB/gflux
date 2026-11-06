#!/usr/bin/env bash
set -euo pipefail
repo_root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
source "$repo_root/scripts/kernel-paths.sh"
kind=${GFLUX_LIBC_KIND:-flux}
compiler=${GFLUX_LIBC_CC:-gcc}
output=${GFLUX_LIBC_ROOTFS:-"$repo_root/build/libc-rootfs"}
source=${GFLUX_LIBC_INIT_SOURCE:-"$repo_root/tests/apps/linux-libc-init.c"}
expected_pkru=${GFLUX_LIBC_ENTRY_PKRU:-GFLUX_MPK_APP_PKRU}
case "$expected_pkru" in
    GFLUX_MPK_APP_PKRU | GFLUX_MPK_KERNEL_PKRU) ;;
    *) echo "unsupported GFLUX_LIBC_ENTRY_PKRU=$expected_pkru" >&2; exit 2 ;;
esac
link_flags=()
start_files=()
end_files=()
case "$kind" in
    flux)
        prefix=${GFLUX_GLIBC_PREFIX:-"$repo_root/build/glibc-install"}
        if [[ ! -f "$prefix/lib/libc.a" ]]; then
            echo "Build the patched Flux glibc first: make build-glibc" >&2
            exit 1
        fi
        prefix=$(cd "$prefix" && pwd)
        # Supply the guest CRT and libc explicitly: no host glibc fallback.
        link_flags=(-nostdlib -isystem "$prefix/include")
        start_files=("$prefix/lib/crt1.o" "$prefix/lib/crti.o")
        ;;
    musl) compiler=${GFLUX_LIBC_CC:-musl-gcc} ;;
    system) ;;
    *) echo "Unknown GFLUX_LIBC_KIND: $kind (flux, musl, system)" >&2; exit 1 ;;
esac
if ! command -v "$compiler" >/dev/null; then
    echo "missing libc compiler: $compiler" >&2
    exit 1
fi
if [[ "$kind" == flux ]]; then
    start_files+=("$("$compiler" -print-file-name=crtbeginT.o)")
    end_files=(-Wl,--start-group "$prefix/lib/libc.a" -lgcc -lgcc_eh -Wl,--end-group
        "$("$compiler" -print-file-name=crtend.o)" "$prefix/lib/crtn.o")
fi
mkdir -p "$output"
"$compiler" -static -O2 -pthread -fno-pie -no-pie -Wall -Wextra -Werror \
    -iquote "$repo_root/kernel/arch/gflux/include/uapi" \
    "-DGFLUX_EXPECTED_APP_PKRU=$expected_pkru" \
    "${link_flags[@]}" "${start_files[@]}" \
    "$source" \
    "$repo_root/tests/apps/linux-libc-entry.S" "${end_files[@]}" \
    -Wl,-e,gflux_libc_start -Wl,-Map,"$output/init.map" -o "$output/init"
echo "Built static libc init ($kind): $output/init (guest use only)"
