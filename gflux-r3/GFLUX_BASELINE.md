# Flux source provenance

Imported from `oslab-ar200ca-225h:~/flux-sosp26-ae/flux`, whose canonical path
is `/mnt/u/tiankaifu/flux-sosp26-ae/flux`, on 2026-09-22 (Asia/Shanghai).

- Source commit: `8ffa052e4a2cd43070078d98e49169432714ef35`
- Source `kernel/` tree: `10f582596c9d905bf2cc00c164772d6d0ed784f7`
- Source `include/` tree: `5ee45064c3d98762b28e811731f04ecd92c0c40a`

The source kernel worktree was clean. Both trees were transferred using
`git archive` of that exact commit. The Linux tree, including its license
files, is copied here. The source `arch/flux` is retained only as `arch/gflux`,
which began as a direct copy plus the previously implemented gFlux ABI/entry
overlay. The duplicate `arch/flux` directory was removed after import; the
original is recoverable from the import commit or the source repository.
The outer public ABI headers are retained in `host-abi/include` so the port
can compile without depending on the original Flux checkout.

This is a source baseline, not evidence that Linux boots under gflux-r0.
The inherited host runtime calls, UINTR instructions, and signal bridge still
require replacement in `arch/gflux`; subsequent commits record those changes.
The original Flux repository has not been modified.
