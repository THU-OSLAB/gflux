#!/usr/bin/env bash
# Apply the port's namespace to an imported Flux Linux tree. Source repositories
# are never passed here: import-r3.sh invokes this only on its destination copy.
set -euo pipefail

destination=${1:?usage: normalize-r3-namespace.sh IMPORTED_LINUX_TREE}
test -f "$destination/arch/gflux/Kconfig"

substitutions='s/(?<![A-Za-z0-9])flux/gflux/g; s/(?<![A-Za-z0-9])FLUX/GFLUX/g; s/(?<![A-Za-z0-9])Flux/gFlux/g; s/\.Lflux/.Lgflux/g'
roots=("$destination/arch/gflux")
if [[ -d "$destination/host-abi" ]]; then
    roots+=("$destination/host-abi")
fi
rg --files -0 "${roots[@]}" -g '!*.md' |
    xargs -0 -r perl -0pi -e "$substitutions" --

# Only the shared Linux files adapted by Flux are renamed. Ordinary upstream
# uses of "flux" (magnetic flux, PMU event names, authors, etc.) are unrelated.
for relative in init/main.c mm/page_alloc.c mm/mm_init.c fs/proc/base.c \
    fs/proc/task_nommu.c fs/eventpoll.c include/linux/flux_elastic.h \
    include/linux/gflux_elastic.h scripts/headers_install.sh tools/Makefile \
    Documentation/lkl.txt; do
    if [[ -f "$destination/$relative" ]]; then
        perl -0pi -e "$substitutions" -- "$destination/$relative"
    fi
done

for relative in arch/gflux/include/uapi/asm/flux_ops.h \
    arch/gflux/include/uapi/asm/flux_oci.h host-abi/include/flux.h \
    include/linux/flux_elastic.h; do
    if [[ -f "$destination/$relative" ]]; then
        parent=${relative%/*}
        name=${relative##*/}
        if [[ -e "$destination/$parent/g$name" ]]; then
            echo "refusing to overwrite renamed header: $destination/$parent/g$name" >&2
            exit 1
        fi
        mv "$destination/$relative" "$destination/$parent/g$name"
    fi
done
if [[ -d "$destination/host-abi/include/flux" ]]; then
    if [[ -e "$destination/host-abi/include/gflux" ]]; then
        echo "both old and new public-header directories exist in $destination" >&2
        exit 1
    fi
    mv "$destination/host-abi/include/flux" "$destination/host-abi/include/gflux"
fi
