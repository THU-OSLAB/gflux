# Experiment host access

The development machine is the i9-9900K, whose OS/Tailscale name is `oslab`
(`100.100.0.24`). From this machine, `ssh oslab-ar200ca-225h` uses the existing
SSH configuration to connect as `tiankaifu` to `100.100.0.18`.

On ar200ca:

- Flux and reference work: `~/flux-sosp26-ae`.
- Original Flux source: `/mnt/u/tiankaifu/flux-sosp26-ae/flux`.
- gFlux repository: `/mnt/u/tiankaifu/gflux-proj`.

The dedicated OneKVM controller is `onekvm-ar200ca`, `100.100.0.17`. On
2026-09-21 the host was powered on but unreachable over SSH and Tailscale.
After the user authorized recovery, one reset through the controller's
`POST /api/atx/power?action=reset_hard&wait=1` restored access. Console and SSH
both identified `ar200ca-225h`; the source commit was then read from the host.
An offline Tailscale status is a connectivity observation, not evidence that
the source tree is absent. Inspect the controller and exact target before any
future recovery operation; recovery must remain within the user's authority.

The original gFlux worktree on ar200ca contains uncommitted earlier bring-up
edits. The new build worktree is
`/mnt/u/tiankaifu/gflux-worktrees/guest-port`, on branch `gflux-guest-port` of
that same repository. The original worktree remains untouched until those
edits are reconciled.
