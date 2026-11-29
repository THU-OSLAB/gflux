# Docker image / OCI bash playground

From the source repository on the workstation:

```sh
./scripts/playground-docker.sh ubuntu:22.04 -- /bin/bash --noprofile --norc -i
```

This deploys the small Python driver to AR200CA (`tiankaifu@100.100.0.18`),
exports the Docker image into an independent OCI rootfs, prints the complete
gflux command, and opens a real guest PTY. Docker is used to obtain the image
filesystem; `gflux-manager run-bundle` executes the process under gflux. The printed
`docker run --runtime=flux` line is a reference to the original gflux interface.

To inspect the OCI configuration and command without starting a VM:

```sh
./scripts/playground-docker.sh --details --print-command ubuntu:22.04
```

`--prepare` exports the image and writes the bundle without launching.
Use `--quiet` to save virtiofsd diagnostics to `run/launcher-*.log`, keeping
the interactive terminal focused on the application. Options
must precede the image name; put the guest program after `--`. With no guest
program, interactive bash is selected. `exit` or Ctrl-D returns to the host.
`/work` and bash history persist inside this playground's exported rootfs.
The original Docker image is unchanged; temporary export containers are removed.

For the prepared AR200CA host, the runtime and state live outside the source
repository at `/mnt/u/tiankaifu/gflux-docker-playground`. The directory contains
`bin/gflux-manager`, `bin/virtiofsd`, `images/gflux-oci.iso`, and `bundles/IMAGE_ID/`.
The bundle records `config.json`, the original Docker image metadata and
`launch.json` with the argument array, working directory and core accounting.
Displayed launch paths are relative to the playground directory.

The default has three guest host threads plus one host sidecar on physical CPUs
`2,4,6,8`; virtiofsd CPU 0 is additional: five physical cores total. VM RAM is
5 GiB, sufficient for the prepared image's 1-GiB contiguous high-RAM guest lease.
`--host-cpus`, `--host-cpu` and `--memory` can override the VM profile.
Host-local launches use the same driver through `sudo`:

```sh
sudo python3 /mnt/u/tiankaifu/gflux-docker-playground/scripts/playground-docker.py ubuntu:22.04
```

`GFLUX_PLAYGROUND_HOST` selects the SSH host; `GFLUX_PLAYGROUND_DIR` selects a
dedicated managed directory. A different host needs matching, prepared runtime
artifacts at the paths above. This driver does not register a new global Docker
runtime. Compilation and VM execution use the selected test host.

The recorded demo uses a real PTY with automated input. It shows command/config
details, startup, Ubuntu bash, a pipeline, persistent files, child bash, `ps`,
and clean exit. The demo MP4 and preview image are stored outside this repository
under the workspace's `artifact/playground/results/20261007-docker-demo/`.
