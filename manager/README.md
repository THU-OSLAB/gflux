# gflux-manager

`gflux-manager` prepares OCI resources, admits host resources and owns an
instance's lifecycle. It depends on `gflux-abi` only; neither L1
implementation is linked in.

## Crates

| Path | Crate | Owns |
| --- | --- | --- |
| `src/` | `gflux-manager` | CLI, OCI preparation, instance supervision, OCI runtime lifecycle |
| `crates/host/` | `gflux-manager-host` | host OS adaptation: process, console, storage, cgroup, file export |
| `crates/vm/` | `gflux-manager-vm` | QEMU lifecycle, QMP client and VM configuration |

## Modules

| Module | Responsibility |
| --- | --- |
| `oci` | Parse OCI configuration once, authorize exports and emit the launch contract |
| `native` | Supervise the L1 Linux runtime process and its workload result |
| `runtime` | OCI runtime commands (`create`, `start`, `state`, `kill`, `delete`) used by the container shim |
| `runner` | `run-bundle`, `run-uos` and QEMU command assembly |
| `supervisor` | signal ownership and child reaping |
| `crates/host/src/platform/` | host process, console and storage providers |

`src/bin/gflux-runtime.rs` is a thin entry point: the lifecycle implementation
lives in `src/runtime/`, and the container directory under `--root` is the only
state it keeps.

## Commands

```sh
gflux-manager doctor
gflux-manager inspect-l2 ELF_PATH
gflux-manager qemu-command [OPTIONS]
gflux-manager run-uos [--name NAME] [--image PATH] [--cpus N] [--memory SIZE] \
    [--accel kvm|whpx|tcg] [--host-cpus LIST] [--l1-cpu CPU]
gflux-manager run-bundle --l1 linux|uos --bundle DIRECTORY --image OCI_BOOTSTRAP_ISO ...
```

`run-bundle --l1 linux` needs `--kernel LIBOS_SO --init INIT --runtime
LIBC_DIRECTORY --host-cpus LIST`. `--l1 uos` boots the supplied ISO. L2
`--memory` is a byte count; the QEMU size syntax applies only to the VM
allocation.

## Build

```sh
cargo build --release -p gflux-manager
cargo test -p gflux-manager
cargo test -p gflux-manager-host -p gflux-manager-vm
```
