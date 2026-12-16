# gflux-manager

`gflux-manager` prepares OCI resources, admits platform resources and owns an
instance's lifecycle. It launches the host process through its CLI.

## Crates

| Path | Crate | Owns |
| --- | --- | --- |
| `src/` | `gflux-manager` | CLI, OCI preparation, instance supervision, OCI runtime lifecycle |
| `crates/platform/` | `gflux-manager-platform` | platform adaptation: OS contract, process, console, exports, cgroup |

## Modules

| Module | Responsibility |
| --- | --- |
| `cli` | Every command implementation and host diagnostics |
| `oci` | Parse OCI configuration once, authorize exports and emit the launch contract |
| `launch` | Supervise the host Linux runtime process and its workload result |
| `runtime` | OCI runtime commands (`create`, `start`, `state`, `kill`, `delete`) used by the container shim |
| `crates/platform/src/` | `process`, `pty`, `exports`, `cgroup` providers |

`src/bin/gflux-runtime.rs` is a thin entry point: the lifecycle implementation
lives in `src/runtime/`, and the container directory under `--root` is the only
state it keeps.

## Commands

```sh
gflux-manager doctor
gflux-manager inspect-linux ELF_PATH
gflux-manager run-bundle --bundle DIRECTORY --kernel GUEST_ELF --init INIT --host-cpus LIST
```

`--init` points to the statically linked bootstrap executable. Applications use
any loader and libc supplied by their own image. The guest `--memory` is a byte
count.

## Build

```sh
cargo build --release -p gflux-manager
cargo test -p gflux-manager
cargo test -p gflux-manager-platform
```
