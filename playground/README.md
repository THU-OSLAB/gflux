# gFlux bash playground (5418)

For the prepared AR200CA Docker-image playground, use
[Docker / OCI bash](docker.md) and `scripts/playground-docker.sh`.

From the local checkout, in a real terminal:

```sh
./scripts/playground.sh
```

The script syncs this checkout to 5418 using the existing SSH alias (via
`oslab-i9-9900`), builds a matching OCI image/launcher there if needed, and
opens interactive bash. It does not compile locally or load Flux kmod.
If `/dev/kvm` is absent, it loads the previously authorized standard
`kvm_intel`/`kvm` modules after checking for other QEMU users, and leaves them
loaded. Passwordless sudo is required on 5418.

Everything is under **`/home/tiankaifu/gflux-playground`** on 5418:

```text
repo/                       managed source mirror and build outputs
state/gflux-oci.iso          completed OCI image
state/gflux-manager              matching launcher
state/virtiofsd              independent copy of the filesystem daemon
state/build.log             build diagnostics
state/bundle/config.json    editable OCI configuration
state/bundle/rootfs/work/   guest /work; retained after exit
run/                        temporary compiler/runtime files and logs
```

No source, rootfs or build tree is placed in `/tmp` or `/var/tmp`. `/work`
is part of a dedicated rootfs, **not** a bind of the host workspace or home.
The initial rootfs copies bash and a small set of trusted host tools plus
their libraries; the OCI bootstrap overlays its fixed Flux runtime only in
the guest mount view. It is not a full distribution or a production sandbox
for untrusted workloads. No package manager/network service is configured.

`exit` or Ctrl-D shuts down the session; guest files and bash history remain.
Ctrl-C/Ctrl-Z go through the guest terminal. Subsequent invocations preserve
the rootfs and its OCI config; there is deliberately no automatic reset.
Do not edit `repo/` on the server: edit the local checkout, then redeploy.
While the VM runs, modify rootfs files only from inside the guest: its exclusive
cache policy assumes there are no simultaneous host-side writers.

```sh
./scripts/playground.sh --prepare   # sync/build only; no terminal required
./scripts/playground.sh --rebuild   # force rebuild, then open bash
./scripts/playground.sh --no-build  # run the last completed image
```

Once prepared, you can also enter directly from a 5418 shell:

```sh
/home/tiankaifu/gflux-playground/repo/scripts/playground.sh --on-host --no-build
```

Default resources: 4 vCPUs (one sidecar plus three Linux CPUs), 2 GiB RAM,
host CPUs `20,4,5,6`, backend CPU0. The script rejects concurrent playground
builds/sessions and refuses to launch alongside an existing QEMU.

Overrides: `GFLUX_PLAYGROUND_HOST`, `GFLUX_PLAYGROUND_DIR` (a named playground
directory under `/home/USER`), `GFLUX_HOST_CPUS` (four CPUs),
`GFLUX_BACKEND_CPU`, `GFLUX_GLIBC_PREFIX`, `GFLUX_VIRTIOFSD`.
Initial tool inputs default to the existing fixed Flux libc install and the
verified virtiofsd from earlier 5418 experiments; only read/copy access is used.
After the first preparation the daemon no longer depends on its old `/tmp`
location. The copied libraries and guest files are never synchronized back
over the original host files or reference repository.

Verified on 5418: real PTY bash, external tools and a pipeline, exit/reentry
with `/work` persistence, terminal restoration, and runtime paths under this
home directory. `tests/integration/test-playground.py` repeats these checks after preparation.
