# gFlux

Source repository for the gFlux native guest-kernel and Linux-runtime work.

## Source layout

- `gflux-r0/`: Rust guest kernel.
- `gflux-r3/`: Linux tree with the `arch/gflux` backend.
- `gflux-env/`: Rust host-side CLI.
- `scripts/`: build, run, and experiment entry points.
- `third-party/glibc/`: the original Flux-modified glibc (Git submodule).

## Build and checks

```sh
make doctor
make check
make build-r3-image
```

Run scripts describe their required environment variables. Linux import
provenance remains in `gflux-r3/GFLUX_BASELINE.md`.

## Flux glibc

The runtime libc is [FastLKL/glibc](https://github.com/FastLKL/glibc), pinned
to `4e63d6b48ffcdd1b5e25a95f11d14c70276ef1f8`, the same revision as the
original Flux repository. Its modified syscall gates at `0x100000` and
`0x100008` are part of the runtime ABI; do not replace it with stock glibc.

```sh
git submodule update --init third-party/glibc
make build-libc-init
GFLUX_INITRAMFS_SOURCE="$PWD/build/libc-rootfs" make build-r3-image
```

The dependency is built out of tree in `build/glibc` and installed into
`build/glibc-install`, without modifying its source or the host libc.
`GFLUX_BUILD_JOBS` controls parallelism. These binaries are guest-only;
do not run them or their dynamic loader directly on the host. Cross-build
mode also prevents install-time execution of the patched `ldconfig`.

`scripts/build-libc-init.sh` defaults to the patched libc and links its CRT
and static archive explicitly. `GFLUX_LIBC_KIND=musl` or `system` selects
supplementary compatibility fixtures, not the formal Flux runtime baseline.
Use `GFLUX_LIBC_ROOTFS` to keep those fixtures in separate output directories.
The default `make build-r3-image` payload remains the small raw-syscall
bring-up fixture; use the explicit initramfs above for Flux glibc testing.

## External design documents

Project designs and experiment notes are intentionally kept outside this Git
repository. The approved design files on i9-9900 are:

- [Native R0/R3 interfaces](/home/oslab/flux-gr3/native-r0-interface-proposal.md)
- [Cooperative core leasing](/home/oslab/flux-gr3/core-leasing-design.md)

Do not recreate an in-repository design archive or treat old bring-up notes
from Git history as the current implementation specification.
