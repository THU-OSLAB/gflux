# gflux-manager runtime

gflux-manager is a Rust library and CLI for the same x86-64 gFlux guest under
standard QEMU. Linux and Windows are the initial host implementations.
Guest R0/R3, Linux syscall numbering and the OCI wire ABI remain separate
from host APIs. macOS is deferred.

## Source layout

- `src/`: Rust host runtime and CLI.
- `tests/`: Host runtime integration tests.
- `../init/`: independent Rust LibOS init and terminal/stdio transports.

The host runtime prepares the launch description consumed by the guest init.
`scripts/build-init.sh` links Rust init with the fixed Flux glibc.
`scripts/build-oci-image.sh` embeds it in the monitor image.
For Linux, `run-bundle --backend linux --bundle BUNDLE --kernel LIBOS_SO
--init INIT --runtime LIBC_DIRECTORY --host-cpus LIST --timer-cpu CPU` owns
the native backend process. RV64 uses `--counter-hz HZ` and its local timer.
Linux `--memory` is a byte count; monitor retains QEMU size syntax.

## Module ownership

| Module | Responsibility |
| --- | --- |
| qemu | Shared VM configuration, validation and argv construction |
| lifecycle | Raw VM ownership, paused bring-up, CPU binding and exit supervision |
| qmp | Bounded JSON requests, matching response IDs, CPU identities and resume acknowledgement |
| platform | OS capabilities, native process ownership and exact CPU binding |
| storage | Authorized export/cache policy and backend/session interfaces |
| console | Guest stdio and terminal session interfaces |
| hostfs, stdio_bridge, terminal_bridge | Existing Linux implementations, reused by the CLI through those interfaces |
| cli | Shared raw VM commands, command display and runtime diagnostics |
| oci / native / runner | Existing Linux OCI preparation and result/timeout policy |

HostBackend provides native process, storage and console providers.
ManagedProcess, StorageSession, StdioSession and TerminalSession
keep lifetimes and failure handling with their owners. Stop/reap the VM
before dropping its storage session. Storage and console factories return
real providers; unsupported hosts return None rather than silently changing
filesystem or isolation semantics.

## Current host support

| Capability | Linux | Windows |
| --- | --- | --- |
| Host accelerator choices | KVM / TCG | WHPX required |
| QMP transport | Unix socket | Loopback TCP |
| Process supervision | Linux signals, process group, parent-death signal | Console events and kill-on-close Job |
| Exact CPU binding | sched_setaffinity | Processor groups + SetThreadGroupAffinity |
| Raw ISO VM commands | Implemented | R0 + MPK-off R3 LMbench/QMP/Job cleanup validated; guest MPK unavailable on tested host |
| OCI / virtio-fs / bridged guest terminal | Existing implementation connected | Interfaces exist; providers not connected |

Windows defaults to WHPX and rejects TCG. Every VM launch checks the system
WHvGetCapability(HypervisorPresent) before creating QEMU or runtime resources.
If the Windows Hypervisor is absent or the WHP API is unavailable, launch fails
with an instruction to enable Hyper-V and Windows Hypervisor Platform and reboot.
There is no automatic feature installation, reboot or emulator fallback.

Capabilities describe implemented host paths. They do not prove that QEMU,
an accelerator, guest MPK/MSRs or required privileges are available.
doctor prints the actual QEMU version and compiled accelerator list on Windows.
The Linux doctor preserves existing build-tool checks.

Windows children start suspended, join an owned Job and then resume. This
prevents a child from executing before Job ownership is established.
QMP obtains native vCPU thread IDs with query-cpus-fast on both hosts;
cont is sent only after every requested CPU binding succeeds.
Windows loopback QMP allocates an available port before QEMU binds it;
port contention causes bring-up failure, never an unpinned fallback.
For WHPX, the default omits an explicit CPU model. --cpu-model allows a
version-specific model after checking the installed QEMU build.

## Build and use

Guest ELF/ISO construction remains on the remote Linux toolchain.
The host CLI can be built for the current OS independently of guest construction:

~~~sh
cargo build --release -p gflux-manager
cargo test -p gflux-manager
cargo clippy -p gflux-manager --all-targets -- -D warnings
cargo check -p gflux-manager --target x86_64-pc-windows-gnu
~~~

The last command checks Windows Rust code from Linux; it does not link or execute
a Windows program. Building a Windows executable on Linux also needs a matching
cross linker; native Windows builds use the normal local Rust toolchain.

On Windows:

~~~powershell
gflux-manager.exe doctor
gflux-manager.exe qemu-command --qemu 'C:\Program Files\qemu\qemu-system-x86_64.exe' --image '.\images\backends/monitor.iso' --accel whpx
gflux-manager.exe run-monitor --qemu 'C:\Program Files\qemu\qemu-system-x86_64.exe' --image '.\images\backends/monitor.iso' --accel whpx --cpus 2 --memory 512M
~~~

run-monitor launches the supplied ISO, including an embedded R3 if present.
Guest images still determine R3 memory leases, MPK configuration and boot ABI.
Do not use run-bundle on Windows until its storage and console providers
are connected. The CLI returns an explicit error for that path.

## Extending a host

Implement the process/affinity operations in a host module, declare only
implemented capabilities, then supply storage and console factories.
Reuse VmConfig, QMP and guest I/O wire protocols. Keep OS-specific handles,
mounts, file descriptors and terminal state inside their providers.
If a provider needs additional resource or transport semantics, extend that
specific contract instead of adding OS branches to the guest or application code.

Keep Rust style aligned with backends/monitor: narrow ownership, direct names,
typed state and small functions. Format and lint both host targets.
Protocol tests exercise asynchronous QMP events, response IDs and command errors;
7 native Windows tests pass, including Job ownership and mandatory-WHPX policy.

On 2026-10-07, after the user enabled Hyper-V/WHP and rebooted Windows 11 Pro
26200 (Ryzen 7500F), WHPX with QEMU 11.1.0 booted the freshly built R0-only ISO.
Both vCPUs were bound to host CPU 0/1 before cont; killing the supervisor left
no owned processes. HypervisorPresent was true in both CIM and WHP queries.
This validates the host bring-up path, not the production MPK or R3/OCI path.

The guest reported pku=false and mpk unavailable with both the default CPU and
--cpu-model max. Requesting max,+pku,enforce made QEMU reject unsupported
CPUID.7.0:ECX.pku before guest execution. A separate direct WHP probe enabled
all supported processor feature banks and XSAVE features, then queried a
throwaway vCPU without executing guest code: CPUID.7.0:ECX=0x405fc6 (PKU bit 3
clear); CPUID.D.0:EAX=0xe7 (PKRU xstate bit 9 clear); CPUID.D.9 all zero.
The probe deleted its vCPU/partition afterwards. Thus the tested WHP partition
itself does not expose PKU/PKRU; this is not evidence that the physical CPU or
every Hyper-V version lacks MPK. Do not force a fake CPU feature or disable MPK
to claim production validation. Keep WHPX mandatory.

Windows workspace reports: experiments/results/20261007T145740Z-report.json,
20261007T145829Z-report.json, 20261007T150210Z-report.json and
20261007T150210Z-whp-cpuid.json. Copies are under the remote project's
ignored target/windows-experiment/windows-host-results directory.

Detailed sources, vendor documentation and investigation boundaries:
[Windows WHP / MPK investigation](../../docs/manager/windows-mpk-investigation.md).

[MPK, single-instance deployment and Linux VM motivation](../../docs/manager/gflux-motivation-mpk-linux-vm.md).

## Full Windows guest diagnostic, 2026-10-07

A freshly built MPK-off R0 + R3 initramfs image now boots with mandatory WHPX,
`--cpu-model max --cpus 2 --memory 512M --host-cpus 0,2`. The existing
`run-monitor` command executes the ISO's embedded R3, not just the R0 boot tests.
The 5 stock artifact LMbench cases passed three repetitions each; the
unchanged test ELFs use the matching Flux glibc. No Windows hostfs or OCI
provider was required because inputs were embedded and /tmp used guest tmpfs.

See [artifact LMbench instructions and results](../../artifact/lmbench/README.md).
This verifies this diagnostic workload on full R3. It does not change the
default MPK-on guest contract, validate MPK isolation, or complete the
Windows OCI/shared-filesystem providers.
