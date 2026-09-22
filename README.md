# gFlux

Source repository for the gFlux native guest-kernel and Linux-runtime work.

## Source layout

- `gflux-r0/`: Rust guest kernel.
- `gflux-r3/`: Linux tree with the `arch/gflux` backend.
- `gflux-env/`: Rust host-side CLI.
- `scripts/`: build, run, and experiment entry points.

## Build and checks

```sh
make doctor
make check
make build-r3-image
```

Run scripts describe their required environment variables. Linux import
provenance remains in `gflux-r3/GFLUX_BASELINE.md`.

## External design documents

Project designs and experiment notes are intentionally kept outside this Git
repository. The approved design files on i9-9900 are:

- [Native R0/R3 interfaces](/home/oslab/flux-gr3/native-r0-interface-proposal.md)
- [Cooperative core leasing](/home/oslab/flux-gr3/core-leasing-design.md)

Do not recreate an in-repository design archive or treat old bring-up notes
from Git history as the current implementation specification.
