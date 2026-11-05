# gFlux networking: mlx5 directpath

The host retains `mlx5_core` on the physical PF and can provision independent
VFs. `gflux-manager --vfio BDF` assigns one VF to a guest. FastNet attaches to its
guest mlx5 interface; it has no native net_device TCP adapter or external
host-queue attachment mode.

## Hot DMA memory

The control arena, RX buffers and TX buffers are separate DMA regions. Each
region is allocated as physically contiguous, at least 2-MiB-aligned memory,
zeroed and touched before registration. CPU access uses the existing R3 direct
map, whose PMD leaves are checked at attach time; no 4-KiB vmap alias is used
for these hot regions. Allocation fails explicitly if these invariants cannot
be met. Large allocations can use the contiguous-page allocator at startup.

RX/TX MKeys use 2-MiB MTT entries with PAS addresses from the DMA API. CQ/WQ
contexts retain their queue-specific 4-KiB PAS format, while the CPU accesses
their backing through a huge direct-map leaf. Packet buffers remain pinned
until queues and memory keys are destroyed; failed hardware teardown retains
the DMA allocation until VM reset.

The address chain is NIC buffer VA → MKey/PAS → guest physical IOVA → host
VFIO/IOMMU → host physical RAM. Guest DMA bookkeeping validates instance RAM
and excludes the private page-table pool; it is not a guest IOMMU boundary.
The measured QEMU RAM backing was entirely THP, but that observation does
not establish the host IOMMU's actual leaf size.

`CONFIG_GFLUX_FNET_IDLE_IRQ=y` remains the default. The polling-only control
disables arm/sleep to isolate wakeup latency and cannot demonstrate LC/BE
CPU lending. A short dedicated-core run reached roughly 12-16 µs P50 and
19-21 µs P99, while the IRQ-idle path still requires investigation.

`CONFIG_GFLUX_FNET_WAKE_PROFILE` is off by default. When enabled,
`/proc/gflux_fnet` reports per-R3-CPU IRQ-callback-to-receiver latency in TSC
ticks and logarithmic microsecond bins: bin 0 is below 1 µs, bin 1 is
[1, 2) µs, and bin 15 is at least 16384 µs. This excludes NIC-to-IRQ delivery
and receiver-to-application wakeup; no traffic-driven profile has yet been
validated. Keep this instrumentation disabled for performance comparisons.

## Code ownership

| File | Responsibility |
| --- | --- |
| `fnet/device.c` | Attachment ABI, interface lifetime, CPU-local polling ownership and counters. |
| `fnet/mlx5-control.c` | Guest mlx5 PD/TD, MKEY, UAR, CQ/RQ/SQ, RSS and TCP steering. |
| `fnet/mlx5.c` | Flux CQ/WQ dataplane, prefetch, DMA buffer lifetime and completion reclaim. |
| `fnet/txbuf.c` | Registered TX mbufs and per-CPU caches. |
| `fnet/core.c`, `tcp*.c`, `trans.c`, `sock.c` | FastNet TCP and socket implementation. |
| `fnet/context.h` | Task-context transport locks and CPU pinning. |

The device layer calls the mlx5 control and polling functions directly. There
is no runtime backend dispatch or legacy host LRPC forwarding path.

## Packet paths and optimization switches

IPv4 TCP destined for the FastNet address is steered into private RX queues.
FastNet polls unarmed CQ/WQ pairs; TX mbufs are registered DMA buffers placed
directly in SQ WQEs. This TCP path uses neither NAPI nor NET_RX softirq.

UDP, ARP, ICMP, IPv6 and traffic outside the steering rule stay on the guest
mlx5 driver's normal queues and Linux protocol stack. Packets arriving on a
direct queue without a matching FastNet TCP connection/listener are copied
into an skb and injected into Linux. Linux fallback does not require a
FastNet native backend. Driver control and health events still use interrupts.

- `GFLUX_FAST_NET_EPOLL`: poll the current CPU's CQ before epoll waits.
- `GFLUX_FAST_NET_LOCAL_CACHE`: retain Flux's per-CPU mbuf caches.
- `GFLUX_FAST_NET_WAKEUP`: original `WF_CURRENT_CPU` hint, off by default.
- `GFLUX_FNET_RX_SCHED_IDLE`: SCHED_IDLE for background RX pollers.

FastNet uses task-context locks and preemption ownership. The waiter publishes
its sleep state before dropping the condition lock. R0 provides device and
CPU resources; this network path adds no R0 scheduler.

## Attachment and hardware requirements

`struct gflux_fnet_config` in `uapi/gflux/fnet.h` is 24 bytes: version, interface
index, IPv4 address/netmask/gateway and one reserved word (must be zero).
Version is 3; the ioctl is `GFLUX_FNET_ATTACH`. IPv4 values use host byte order.
There is no backend selector or compatibility implementation of older ABIs.
Queue and DMA pointers stay private to the guest kernel.

FastNet requires a PCI mlx5 Ethernet interface with the guest's built-in
`MLX5_CORE_EN`, regular RX queues, 64-byte CQEs, UAR doorbells, DMA MKEYs,
Toeplitz RSS/RQT and IPv4 TCP hardware steering. MTU is at most 1500; each
possible guest CPU owns one RX/TX pair, with at most 64 pairs. ConnectX-4 Lx
VFs on 5418 are the tested hardware. Other mlx5 generations require hardware
validation; virtio and other NIC drivers are not FastNet backends.

The dataplane follows Flux/Caladan direct CQ/WQ access, but the resource
creation differs from the old external mode: the guest control plane creates
queues through `mlx5_core`, rather than importing host-created queue pointers.
Junction's shared receive buffers, multi-packet RX and centralized event
monitoring are separate features and are not implemented here.

## Lab topology and host VF pool

- Server: `ne5260m7-5418y`, `100.100.0.47`.
- Connected PF: `0000:69:00.0`, `ens5f0np0`, `192.168.60.70`, 10Gb/s; also carries NFS.
- Prepared VF pool: `69:00.2` / MAC `02:67:66:6c:75:01` / IOMMU group 129;
  `69:00.3` / MAC `02:67:66:6c:75:02` / group 130.
- Client: `x570-5950x.ts.oslab.vip`, `192.168.60.180`, connected on the data network.
- Smoke guest: `192.168.60.71/24`, TCP echo port `18080`, Linux UDP echo port `18081`.

```sh
cd /home/tiankaifu/gflux-proj
sudo ./scripts/provision-network-vf.sh --pf 0000:69:00.0 --count 2 \
  --manifest "$PWD/build/network-vfs.json"
```

The pool operation is idempotent for already prepared VFs. Resizing requires
`--resize-unused`, matching gFlux MAC tags, vfio-pci binding, and no open VFIO
groups. It never unbinds the PF. Another guest can use the second VF; the
physical card is shared through the host PF's SR-IOV machinery.

Guest PF sharing through a Junction-style queue broker still requires the
multi-R3 owner/grant protocol. It is not represented by these host VF-pool
checks or claimed as implemented.

## Build and run

```sh
./scripts/build-network-image.sh

sudo ./target/release/gflux-manager run-monitor \
  --name gflux-network --image build/gflux-monitor-linux.iso \
  --cpus 4 --memory 8G --host-cpus 2,4,6,8 --vfio 0000:69:00.2 \
  --bios /mnt/u/tiankaifu/flux-gr3-lmbench-20261002/build/seabios-rel-1.17.0/out/bios.bin
```

R0 admits the exercised ConnectX-4 Lx VF and protects
MSI-X table/PBA pages. Mixed initialization views use checked scalar MMIO
cookies. Low BAR placement uses this host's existing SeaBIOS 1.17 image and
`pci64=off` firmware setting. Ordinary register/UAR pages are directly mapped.

FastNet currently attaches once per R3 lifetime. Hotplug, detach and active
interface reconfiguration are unsupported. DMA isolation between
future R3 instances within one VM needs separate owner/queue authority.

## Validation and measurement

The smoke verifies socket identity, duplicate-attachment rejection, actual
epoll readiness, concurrent TCP connections, exact echo bytes, Linux UDP socket
identity and packet counts. The UDP endpoint lets an independent client verify
that non-TCP traffic still uses Linux after FastNet attachment.
On x570:

```sh
python3 network-client.py 192.168.60.71 --connections 8 --rounds 10
python3 network-rtt.py 192.168.60.71 --samples 3000 --size 64
```

If the client interface uses jumbo frames while the guest MTU is 1500, set a
host route with matching MTU before testing UDP/ICMP. Restore it after testing:

```sh
sudo ip route add 192.168.60.71/32 dev enp4s0f0np0 src 192.168.60.180 mtu 1500
# Run the client checks, including UDP echo on port 18081.
sudo ip route del 192.168.60.71/32 dev enp4s0f0np0
```

Compare the preserved directpath image and the current image with the
same VF, CPUs, RAM, client and payload. Run timing separately from builds.
The RTT probe is an idle TCP echo microbenchmark; it does not establish AE
application throughput, interference behavior or SLO capacity. Keep raw samples.

The performance client is built and maintained in the sibling gFlux artifact,
[network-intensive client](../../../artifact/network-intensive/README.md).
Its Junction source/dependency locks, patch series and build/run entry points
are independent of the kernel source and external Flux AE binary paths.
