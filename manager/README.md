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
| `runtime` | OCI runtime commands (`create`, `start`, `state`, `exec`, `kill`, `delete`) used by the container shim |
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

Use the same runtime root for recovery. The runtime publishes a complete
directory before the supervisor may acquire resources. A later create or
delete discards any unpublished staging directory. For a published container,
check `state` and use `delete --force ID` to abandon that generation. This
also resumes a deletion interrupted after the public state disappeared.
The ID remains reserved until cleanup and poststop processing finish.

Before the start gate opens, another start can undo an interrupted IPv4
handoff and collect the configuration again. Once the gate opens, never
issue a second start for that generation. The guest's started marker commits
the handoff. Keep a joined namespace accessible at its original path through
cleanup. If the namespace or interface changed, restore access to the
original resource and retry deletion. A runtime-created namespace has no
reopen path once its supervisor exits.

The runtime records each completed poststop attempt, including a hook error.
A crash between an external side effect and its acknowledgement can cause
that hook to run again. Use idempotent hooks. Recovery requires another CLI
operation and intact runtime state. It does not replay poststart or provide
power-loss recovery.

`gflux-runtime features` reports recognized Linux namespaces, capabilities,
cgroup v2, ID-mapped mounts, seccomp and guest security module support. Its
hook list follows the operator setting below. Feature discovery describes
runtime support. A specific deployment still needs the matching guest
kernel, controllers and policies.

The private state format has changed. Stop and delete containers with their
original runtime before replacing it. There is no live migration of state.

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
