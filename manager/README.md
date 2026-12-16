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

## OCI resource limits

The manager translates these `linux.resources` fields into guest cgroup v2
settings for standalone containers and Pod members.

| OCI field | Guest control |
| --- | --- |
| `cpu.quota`, `cpu.period` | `cpu.max` (microseconds) |
| `cpu.cpus`, `cpu.mems` | `cpuset.cpus`, `cpuset.mems` (guest CPU and NUMA IDs) |
| `memory.limit` | `memory.max` (bytes) |
| `pids.limit` | `pids.max` (tasks, including threads) |
| `unified` | `memory.high`, `memory.max`, `memory.oom.group`, `pids.max` |

For memory and task ceilings, use `-1` in structured fields or `"max"` in
`unified` for an unlimited setting. Zero is a real PID limit. Conflicting
structured and unified limits and unsupported unified keys are rejected.
Guest limits operate within the CPUs and RAM assigned to the sandbox.

The manager and guest init must be built together. Init applies the policy
before starting the workload. An application with a private cgroup namespace
and a cgroup2 mount can read its own limits at the mount root. Processes
started by `exec` join the same workload cgroup.

## Build

```sh
cargo build --release -p gflux-manager
cargo test -p gflux-manager
cargo test -p gflux-manager-platform
```
