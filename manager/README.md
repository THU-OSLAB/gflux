# gflux manager

Use [`gflux-manager run-bundle`](../README.md#build-and-run) for a single
foreground run. Use `gflux-runtime` for a container with separate `create`
and `start` operations, hooks, persistent overlay storage or `exec`.

`gflux-manager doctor` checks access to `/dev/gflux`.
`gflux-manager inspect-linux ELF_PATH` prints the guest entry and load segments.

## OCI runtime features

`gflux-runtime features` reports the capabilities of this build. Available
controllers and policies also depend on the guest kernel and deployment.
Use matching builds of the manager, init, guest, host and kernel module.

### Create and start

For standalone containers and Pod sandboxes, set `GFLUX_KERNEL` to the
guest ELF, `GFLUX_INIT` to the static init binary and `GFLUX_HOST_CPUS` to
a CPU list such as `0,1`. The host executable defaults to `gflux-host-linux`
beside the ELF. Override it with `GFLUX_HOST_EXECUTABLE`. `GFLUX_MEMORY_BYTES`
sets guest RAM in bytes and defaults to 512 MiB.

`create` takes one snapshot of `config.json`. Mount sources and the network
namespace stay live. The shim sees the supervisor PID while the container
runs. Stopped state omits the PID. `exec --process FILE` requires a running
container. For a terminal exec, pass `--console-socket PATH`. Omit that
option for pipes.

### Process settings

- Both launch and exec accept `process.scheduler` and `process.ioPriority`.
  The guest supports OTHER, BATCH, IDLE, FIFO, RR and DEADLINE scheduling
  and RT, BE and IDLE I/O classes with priority 0–7.
- A private `user` namespace requires nonempty `linux.uidMappings` and
  `linux.gidMappings`. Outer IDs refer to the guest. Joining a host user
  namespace by path is unsupported. A bind with `idmap` or `ridmap` uses
  its own mapping pair or inherits the container maps. File ownership on
  the source stays unchanged.
- Set one of `GFLUX_APPARMOR_POLICY` and `GFLUX_SELINUX_POLICY` to a compiled
  policy file on the runtime machine. Init loads it in the guest. Pod members
  share that policy. Request a transition with `process.apparmorProfile`
  or `process.selinuxLabel`. A missing or mismatched policy fails startup.

### Root filesystem

The engine owns the root and its backing data. A standalone writable root
can use `org.gflux.rootfs=overlay` with `org.gflux.rootfs.upper` pointing
to an existing nonempty image file or block device. Supply an absolute path
outside all exports. The only supported `org.gflux.rootfs.fstype` is `ext4`,
the default. The engine must ensure exclusive access to regular images.
Read-only roots and Pod members use directory exports.

### Hooks

Leave `GFLUX_TRUSTED_HOOKS` unset for untrusted bundles. Set it to `1` in the
runtime environment only for trusted bundles and executables. Runtime hooks
run with the runtime's authority. Hooks receive OCI state on stdin, with the
supervisor PID on the runtime side and the workload PID in the container.

| Stage | Execution context |
| --- | --- |
| `prestart`, `createRuntime` | Runtime after guest mount setup |
| `createContainer` | Guest before the root switch, using a static executable copied from the runtime path |
| `startContainer` | Workload root after start, before application exec |
| `poststart`, `poststop` | Runtime after start and during removal, respectively |

A failed create or start hook blocks startup. Failures in post hooks count
as completed attempts and produce warnings. A crash between a side effect
and its acknowledgement can repeat the call. Use idempotent post hooks.

## Recovery

Keep `--root` consistent across commands. The default `/run/gflux` is
usually volatile. For recovery across reboots, provision a protected,
persistent local directory owned by the runtime user. Before upgrading
from a state format without boot IDs, stop and delete the old containers
with their original runtime.

A short-lived peer holds the instance lock during create, start and delete.
If the CLI disappears, the peer rolls back an incomplete create, restores
unreleased network state or finishes deletion. After start release it
preserves a successfully started workload and removes an uncommitted one.

| Situation | Command and effect |
| --- | --- |
| Both CLI and peer exited | `gflux-runtime --root ROOT recover ID` resumes pending poststart for a running instance or poststop for a retiring one. Pending hooks require the same trust setting. |
| Host restarted | Mount the state filesystem and run `gflux-runtime --root ROOT recover` before new tasks. This retires previous-boot records, skips current instances and leaves malformed records for inspection. |
| Abandon a current instance | `gflux-runtime --root ROOT delete --force ID` stops it and retries cleanup. Keep the original network namespace path available for recovery. |

The engine handles workload restart, snapshots and CNI leases. Recovery
does not signal previous-boot PIDs or remove new kernel objects by old IDs.

### Containerd ownership

Allow containerd to reconnect or clean up first. Query unresolved tasks in
the original PID namespace with `gflux-runtime --root ROOT reconcile ID`.
The report separates OCI `status` from `ownership` and identifies the
locked instance with an opaque `generation`.

| Ownership | Meaning |
| --- | --- |
| `untracked` | No verified direct runc-v2 shim at create |
| `managed` | Original shim still running |
| `pending` | Shim exited, original task directory remains |
| `replaced` | Task directory or parent changed identity |
| `hasMembers` | Published members still depend on the sandbox |
| `orphaned` | Original shim gone, same parent directory, no task entry or dependent members |

A moved directory can also appear absent. Only after confirming abandonment,
use `gflux-runtime --root ROOT reconcile --remove GENERATION ID`. It rechecks
the generation and `orphaned` status under the lock before stopping the
workload and running the normal deletion path.

## OCI resource limits

Init applies `linux.resources` before the workload starts. Processes launched
by `exec` join the same guest cgroup. With a private cgroup namespace and a
cgroup2 mount, the application can read its limits at the mount root.

| OCI field | Guest control |
| --- | --- |
| `cpu.quota`, `cpu.period` | `cpu.max` (microseconds) |
| `cpu.cpus`, `cpu.mems` | `cpuset.cpus`, `cpuset.mems` (guest CPU and NUMA IDs) |
| `memory.limit` | `memory.max` (bytes) |
| `memory.reservation` | `memory.low` (best-effort memory protection, bytes) |
| `hugepageLimits` | `hugetlb.<size>.max` and reservation limits where available |
| `blockIO` | `io.weight` and per-device `io.max` for read/write BPS and IOPS |
| `pids.limit` | `pids.max` (tasks, including threads) |
| `unified` CPU controls | `cpu.max`, `cpu.weight`, `cpuset.cpus`, `cpuset.mems` |
| `unified` memory and task controls | `memory.min`, `memory.low`, `memory.high`, `memory.max`, `memory.oom.group`, `pids.max` |

Use guest block device numbers and supported page sizes (for example,
`2MB`). A HugeTLB limit caps an existing pool. Block throttles apply to
guest block devices. Hostfs bind mounts use a different I/O path. The v1
`leafWeight` controls are unsupported.

For memory and task ceilings, use `-1` in structured fields or `"max"` in
`unified` for an unlimited setting. Zero is a real PID limit. Conflicting
structured and unified limits and unsupported unified keys are rejected.
This allowlist limits compatibility with OCI's [unified setting](https://github.com/opencontainers/runtime-spec/blob/v1.2.1/config-linux.md#unified),
which also requires attempting writes for unknown controller settings.
Guest limits operate within the CPUs and RAM assigned to the sandbox.

`cpu.max` accepts a quota or `max`, optionally followed by the period in
microseconds. An omitted period retains the configured period or defaults
to 100000. `cpu.weight` accepts 1 through 10000. When `cpu.shares` is also
set, the converted weights must agree. CPU and NUMA lists use guest IDs
and must match exactly when supplied through both interfaces.
