# gflux

gflux is an application kernel for x86-64 Linux containers. Like gVisor, it
isolates each container behind its own user-space kernel and runs on bare metal
or inside a VM without nested virtualization. Rather than reimplementing a
subset of the Linux syscall surface, gflux runs a complete Linux 7.2 kernel per
sandbox, avoiding gVisor's compatibility gaps and syscall interception overhead.

<p align="center">
  <a href="playground/assets/gnome.png"><img src="playground/assets/gnome.png" width="49%" alt="Debian 13 GNOME Activities with Files and Terminal"></a>
  <a href="playground/assets/firefox.png"><img src="playground/assets/firefox.png" width="49%" alt="Firefox ESR About window next to GNOME Terminal"></a>
</p>

A Debian 13 container booting `systemd` as PID 1 inside gflux, running a
Wayland GNOME desktop over RDP and Firefox ESR.

## OCI runtime compatibility

The Linux x86-64 integration suite covers **39 selected OCI runtime
features**. Each entry has a passing scenario. Full OCI conformance remains
unverified. Run `gflux-runtime features` to inspect the runtime's declared
support.

| Area | Verified | Integration coverage |
| --- | ---: | --- |
| Lifecycle | 6/6 | Create, start, state, kill, delete and six lifecycle hook stages |
| Process | 7/7 | UID/GID, supplementary groups, umask, rlimits, terminal I/O, scheduler policy and I/O priority |
| Security | 6/6 | Capabilities, no new privileges, seccomp, device rules, AppArmor profiles and SELinux process labels |
| Mounts | 5/5 | Read-only root, bind mounts, tmpfs, mount propagation and ID-mapped binds |
| Namespaces | 8/8 | PID, mount, network, IPC, UTS, cgroup, time and private user namespaces |
| Resources | 7/7 | CPU quota, CPU weight, cpusets, memory limits, PID limits, HugeTLB and block I/O limits |

Hooks require explicit operator approval for trusted bundles. AppArmor and
SELinux use separate guest boots with an operator-supplied policy. See
[OCI setup and scope](manager/README.md#oci-runtime-features) and
[resource controls](manager/README.md#oci-resource-limits).

## Application compatibility

**All eight workloads below passed** on x86-64 with Docker 29.10.2 and
gflux. Each ran as a non-root user with all Linux capabilities dropped
and `no-new-privileges` enabled.

| Application or runtime | Version tested | Verified behavior |
| --- | --- | --- |
| PostgreSQL | 16.16 | Role permissions, transaction isolation, crash recovery and offline page checksums |
| Redis | 7.0.15 | Concurrent clients, key expiry, background saves and recovery from RDB and AOF files |
| SQLite | 3.45.1 | Reader snapshots, writer contention and WAL recovery after an unclean exit |
| Nginx | 1.24.0 | Static files, worker replacement on reload and graceful shutdown |
| Python | 3.12.3 | Multiprocessing with `fork` and `spawn`, `ctypes` callbacks and `asyncio` subprocesses |
| Node.js | 18.19.1 | V8 TurboFan compilation, worker threads, asynchronous file I/O and HTTP |
| OpenJDK | 21.0.13.1 | HotSpot JIT compilation, virtual threads, mapped files, full GC and guest CPU and memory detection |
| Go | 1.22.2 | Goroutines on distinct OS threads and 24 concurrent HTTP requests |

The database tests reopened the same data volume in a fresh container.
Compiler logs confirmed JIT compilation in both V8 and HotSpot.

| Integration | Verified behavior |
| --- | --- |
| Docker bridge | Nginx proxied requests to Python in a separate container across 50 start and stop cycles. Both services exited cleanly and Docker removed their network endpoints each time. |
| Database clients | A Python client used four threads to write 24 rows to PostgreSQL and cache their IDs in Redis. Each ran in a separate container. Counts and sums matched. |
| Docker exec | Four sandboxes ran 140 concurrent exec sessions. An 8 MiB transfer across a paused and resumed reader passed a SHA-256 check. |
| OCI resource limits | Structured and `unified` settings gave the initial process and `exec` matching [CPU and memory limits](manager/README.md#oci-resource-limits). Crossing `memory.high` triggered throttling, and a fork at `pids.max` returned `EAGAIN`. |
| Pod JVMs | Two OpenJDK 21 instances in one Pod detected their own limits (1 CPU and 192 MiB, 2 CPUs and 384 MiB). Java processes started via `exec` reported the same values. |
| Kubernetes | Two containers in one Pod ran with separate CPU and memory limits. After one exceeded its memory limit, kubelet restarted it while its peer kept running. |

At the syscall level, **389 distinct Linux Test Project (LTP) cases** have
passed across 14 selected test groups, including scheduling, socket I/O and timers.

## Architecture

![gflux application kernel architecture](playground/assets/architecture.png)

Each sandbox runs a complete [Linux 7.2 guest kernel](guest/arch/gflux/README.md)
inside a confined [host process](host/README.md) using the host's own
page tables (`Host PT`), while each container application runs on a private
hardware page table (`App PT`) owned by the
[kernel module](host/kmod/README.md) (`gflux.ko`).

On a syscall, page fault, or interrupt, the module's switcher swaps `CR3`
directly between the application and the guest kernel using hardware PCID tags
(`NOFLUSH`), bypassing the host Linux syscall and scheduler path. The guest
kernel publishes application PTE updates in explicit batches rather than
relying on host `mmap` calls or shadow page-table write traps, and uses a
restricted `io_uring` plus host-event IRQs for asynchronous I/O.

Even if a guest kernel is compromised, the host process stays confined from the
outside by a seccomp allowlist, Landlock, and dropped capabilities: host `bpf`,
device creation on exports, and closing or repurposing the reserved control and
`io_uring` descriptors are all denied. In the kernel, `gflux.ko` validates
the address range, RAM backing and permission bits of every published PTE.
The guest follows Linux mapping permissions. Applications can opt into
Memory-Deny-Write-Execute (MDWE) with `PR_SET_MDWE`. Outside the sandbox,
[gflux-manager](manager/README.md) handles OCI setup and container lifecycle.

## Performance

| Benchmark | gflux | runc | gVisor | Kata-PVM | UML |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `getppid` (µs) ↓ | **0.227** | 0.065 | 3.075 | 0.214 | 3.506 |
| Fork + exit (µs) ↓ | **81.70** | 53.15 | 450.08 | 625.00 | 747.50 |
| Pipe round trip (µs) ↓ | **2.32** | 2.43 | 16.59 | 12.28 | 16.68 |
| `fluidanimate` (4 sandboxes, jobs/s) ↑ | **2.239** | 2.317 | 2.200 | 1.639 | 1.352 |
| Memory (128 instances, MiB/instance) ↓ | **17.13** | 6.22 | 19.11 | 116.98 | 10.43 |

All numbers were measured on the same AMD EPYC 9B45 (three-run medians for
latency and throughput). `runc`, gVisor (`systrap`), and Kata-PVM are from
Dec 11, 2026; gflux (`b8fce907f3`) and User-Mode Linux (UML) are from
Dec 14, 2026. `fluidanimate` is from PARSEC, run across four single-core
sandboxes. Memory is the drop in available host RAM divided by 128 running
instances (Docker + gflux and standalone UML each had 128 MiB of guest RAM;
Kata-PVM had 256 MiB).

## Build and run

Requirements: a dedicated x86-64 test VM with FSGSBASE, an IDT-based kernel
(not FRED), `pti=off`, and `ia32_emulation=0`. Tested on Ubuntu
`6.8.0-155-generic`. You also need matching kernel headers, standard Linux
kernel build tools, Python 3, and Rust.

```sh
make -j"$(nproc)" build SMP=1 MAX_CPUS=4
make kmod
cargo build --release -p gflux-manager
./scripts/build-init.sh
```

Load the module and run an OCI bundle (`config.json` + `rootfs/`):

```sh
sudo insmod host/kmod/gflux.ko
sudo target/release/gflux-manager run-bundle --bundle ./bundle \
    --kernel build/linux/gflux-guest.elf --init build/init-x86/init --host-cpus 0
```
