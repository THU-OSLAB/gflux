# gflux-r3

This directory will contain the Linux/Flux ring-3 component. The new backend
lives under `arch/gflux`; it must use the explicit gFlux ABI and must not issue
the original `/dev/flux*` ioctls or depend on host signals for page faults.

The Linux source import is intentionally a separate, auditable step. Run
`scripts/import-r3.sh /mnt/u/tiankaifu/flux-sosp26-ae/flux/kernel` once the M0
kernel baseline is committed. The script refuses to modify the source tree.

