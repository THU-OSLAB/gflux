# gflux-manager

`gflux-manager` prepares OCI resources, admits platform resources and owns an
instance's lifecycle. It launches the host process through its CLI.

## Crates

| Path | Crate | Owns |
| --- | --- | --- |
| `src/` | `gflux-manager` | CLI, OCI preparation, instance supervision, OCI runtime lifecycle |
| `crates/hooks/` | `gflux-hooks` | OCI hook validation, state input and execution deadlines |
| `crates/platform/` | `gflux-manager-platform` | platform adaptation: OS contract, process, console, exports, cgroup |

## Modules

| Module | Responsibility |
| --- | --- |
| `cli` | Every command implementation and host diagnostics |
| `oci` | Snapshot OCI input, admit resource policy and prepare exports and the launch contract |
| `launch` | Supervise the host Linux runtime process and its workload result |
| `runtime` | OCI runtime commands (`create`, `start`, `state`, `exec`, `kill`, `delete`) used by the container shim and operator-driven task reconciliation |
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

## OCI runtime features

Rebuild the manager, init and guest together. Existing build directories reuse
their kernel configuration. For the new controllers and security modules,
build from the updated guest defconfig in a fresh output directory.

### Lifecycle and state

`gflux-runtime create` reads the bundle configuration once. Admission and Pod
selection use those bytes. The supervisor reads a private copy from the
runtime directory and removes it before publishing exports. File contents,
mount sources and the network namespace remain live resources.

The runtime publishes the container identity, supervisor identity and post
hooks together under the container lock. The state command and runtime hooks
use the supervisor PID. Container hooks see the workload PID in its own PID
namespace. Stopped state omits the PID. If startup fails after releasing the
start gate, the runtime tears down that generation before returning the error.

#### Interrupted commands

Each create, start and delete arms a short-lived recovery process before
changing resources. It shares the instance lock and, during IPv4 handoff,
holds a descriptor for the original network namespace. The CLI waits for
the peer to acknowledge these descriptors. On normal return the peer exits.
It does not run alongside the application after the command ends.

| Interrupted command | If the CLI disappears without reporting completion |
| --- | --- |
| Create | Discard unpublished state or stop and remove the published generation. A completed create leaves the container available for start. |
| Start before release | Restore the network and leave the container available for another start. |
| Start after release | Stop and remove an uncommitted generation. If the guest has published `started`, preserve the workload and resume unacknowledged poststart callbacks while it is running. |
| Delete | Finish resource cleanup and resume poststop from the first unacknowledged callback. The ID remains reserved until this finishes. |

If both the CLI and recovery peer die, keep the same runtime root. Use
`recover ID` to finish pending poststart hooks for a running container or
poststop hooks for a retiring one. Use `delete --force ID` to abandon an
instance. Keep the original network join path available for retries.
Without a namespace descriptor or supervisor the runtime can only reopen
a joined namespace after checking its identity.

Poststart and poststop share per-hook completion records. A warning-only
hook failure counts as a completed attempt. A crash between an external
effect and its acknowledgement can repeat the effect. Use idempotent hooks.
Explicit recovery requires `GFLUX_TRUSTED_HOOKS=1` before executing any
pending callback. Enable this only for trusted state and executables.

#### Recovery after a host reboot

Provision a dedicated, protected local state directory on persistent
storage and use the same `--root` for all commands. The default
`/run/gflux` is normally volatile. Records lost with a tmpfs cannot be
recovered. Run the following after mounting the state filesystem, before
starting new tasks. Substitute the actual runtime root.

```sh
gflux-runtime --root /var/lib/gflux/runtime recover
```

With no ID, `recover` retires previous-boot generations and resumes their
poststop callbacks. It drops old cgroup bookkeeping without removing any
current kernel objects. It leaves current-boot instances alone. A malformed
instance record causes a reported error and remains available for inspection.
Fix the reported issue and rerun recovery. A named `recover ID` can also
retire a single previous-boot instance.

The runtime binds kernel identities to the Linux boot ID. It never replays
poststart for a previous boot or signals an old PID during recovery. This
restores runtime bookkeeping only. The engine and storage providers remain
responsible for restarting workloads, snapshot recovery and CNI allocation.

`gflux-runtime features` reports recognized Linux namespaces, capabilities,
cgroup v2, ID-mapped mounts, seccomp and guest security module support. Its
hook list follows the operator setting below. Feature discovery describes
runtime support. A specific deployment still needs the matching guest
kernel, controllers and policies.

The private state format has changed. Stop and delete containers with their
original runtime before replacing it. There is no live migration of state.

### Containerd ownership and recovery

Let containerd reconnect to its shim or run its own cleanup first. For an
unresolved task, inspect one ID from the original runtime root and PID
namespace. This gflux extension leaves the OCI state response unchanged.

```sh
gflux-runtime --root ROOT reconcile ID
```

The JSON report separates OCI `status` from `ownership`. It includes an opaque
`generation` for the locked instance and, when recorded, the original
containerd `namespace` and `shimPid`.

| Ownership | Meaning |
| --- | --- |
| `untracked` | No verified direct runc-v2 shim at create. Standalone OCI containers stay under their caller's control. |
| `managed` | The original shim process is live, including while containerd restarts. |
| `pending` | The shim exited and the original task bundle still exists. Allow containerd to recover it. |
| `replaced` | The task directory or its parent changed identity. Investigate the replacement. |
| `hasMembers` | An otherwise abandoned sandbox still has published members. Resolve those first. |
| `orphaned` | The original shim exited, the original namespace directory is intact, the task entry is absent and no members depend on this generation. |

A missing task entry can also mean that an operator moved it. Only after
confirming abandonment, pass the generation from that report to stop and
remove the instance. The runtime checks eligibility again under the lock.

```sh
gflux-runtime --root ROOT reconcile --remove GENERATION ID
```

This operation uses the normal teardown and poststop path. It leaves
containerd metadata, snapshot management and CNI leases to their owners.
No elapsed timeout triggers automatic removal. Unknown launchers and
records without shim metadata are ineligible.

### Process and namespace settings

The initial workload and `exec` accept `process.scheduler` and
`process.ioPriority`. Linux applies OTHER, BATCH, IDLE, FIFO, RR and DEADLINE
policies subject to kernel admission. I/O classes are RT, BE and IDLE with
priority 0–7. Scheduling applies inside the guest.

For a private user namespace, supply `linux.uidMappings` and
`linux.gidMappings` with the `user` namespace entry. Both maps must be
nonempty. The outer IDs are guest IDs as seen by hostfs. Joining an existing
user namespace by host path is unsupported. A bind with `idmap` or `ridmap`
uses the container mappings unless the mount supplies its own pair. Guest
VFS applies the mapping to a detached hostfs mount. Source ownership is
preserved. Recursive mapping applies to the guest mount tree.

### Hooks

Runtime-side hooks execute programs with the runtime's authority. Leave
`GFLUX_TRUSTED_HOOKS` unset for untrusted OCI input. Only set it to `1`
in the runtime operator's environment for trusted bundles and hook programs.
The lifecycle CLI snapshots the hook lists at create. The one-shot
`run-bundle` command does not implement the create/start hook protocol.

| Stage | Execution context |
| --- | --- |
| `prestart`, `createRuntime` | Runtime, after guest mount setup and before the root switch |
| `createContainer` | Guest before the root switch, using a static executable copied from the runtime path |
| `startContainer` | Workload root at start, before application exec |
| `poststart`, `poststop` | Runtime after start and after removal, respectively |

Hooks receive JSON state on stdin and send output to stderr. A failed create or start hook blocks
startup. Errors in post hooks are logged and the remaining hooks continue.
Keep hook execution within the runtime's existing launch deadlines.

### Guest security policy

The operator can supply one compiled policy per sandbox using
`GFLUX_APPARMOR_POLICY` or `GFLUX_SELINUX_POLICY` in the manager's environment.
The value is a file path on the runtime machine. Init loads the policy in
the guest before starting workloads. Pod members share that guest policy.
Use `process.apparmorProfile` or `process.selinuxLabel` to request a process
transition. Missing policy and conflicting requests fail startup. These
options do not load policy on the host or relabel the image filesystem.

## OCI resource limits

The manager translates these `linux.resources` fields into guest cgroup v2
settings for standalone containers and Pod members.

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

For example, the following OCI fragment sets a half-CPU quota, a weight of
250, 4 MiB of best-effort memory protection and a 64 MiB memory limit.

```json
{
  "linux": {
    "resources": {
      "memory": {"reservation": 4194304, "limit": 67108864},
      "unified": {"cpu.max": "50000 100000", "cpu.weight": "250"}
    }
  }
}
```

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
