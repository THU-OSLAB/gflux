# gflux-manager

`gflux-manager` prepares OCI resources, admits platform resources and owns an
instance's lifecycle. It depends on `gflux-abi` only; neither host
implementation is linked in.

## Crates

| Path | Crate | Owns |
| --- | --- | --- |
| `src/` | `gflux-manager` | CLI, OCI preparation, instance supervision, OCI runtime lifecycle |
| `crates/platform/` | `gflux-manager-platform` | platform adaptation: OS contract, process, console, exports, cgroup, VFIO |
| `crates/vm/` | `gflux-manager-vm` | QEMU boot, QMP client and VM configuration |

## Modules

| Module | Responsibility |
| --- | --- |
| `cli` | Every command implementation and host diagnostics |
| `oci` | Parse OCI configuration once, authorize exports and emit the launch contract |
| `launch/qemu` | `run-bundle`, `run-uos` and QEMU assembly for the uos host |
| `launch/linux` | Supervise the host Linux runtime process and its workload result |
| `runtime` | OCI runtime commands (`create`, `start`, `state`, `kill`, `delete`) used by the container shim |
| `crates/platform/src/` | `os` contract, `process`, `console`, `exports`, `cgroup` and `vfio` providers |

`src/bin/gflux-runtime.rs` is a thin entry point: the lifecycle implementation
lives in `src/runtime/`, and the container directory under `--root` is the only
state it keeps.

## Commands

```sh
gflux-manager doctor
gflux-manager inspect-linux ELF_PATH
gflux-manager qemu-command [OPTIONS]
gflux-manager run-uos [--name NAME] [--image PATH] [--cpus N] [--memory SIZE] \
    [--accel kvm|whpx|tcg] [--host-cpus LIST] [--host-cpu CPU]
gflux-manager run-bundle --host linux --bundle DIRECTORY --kernel GUEST_SO --init INIT --host-cpus LIST
```

`--init` points to the statically linked bootstrap executable. Applications use
any loader and libc supplied by their own image. The guest `--memory` is a byte
count; the QEMU size syntax applies only to the VM allocation. OCI bundles on
`uos` require its switcher.

## Build

```sh
cargo build --release -p gflux-manager
cargo test -p gflux-manager
cargo test -p gflux-manager-platform -p gflux-manager-vm
```
