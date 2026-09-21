# gFlux

gFlux is a secure-container research prototype that runs Flux as ring 3 inside
a purpose-built Rust guest kernel (ring 0). It moves Flux's privileged host
module contract into a small, explicit guest ABI so the host only needs stock
KVM and the guest can run on Intel or AMD.

The project has three goals:

1. remove Flux's Intel UINTR requirement by delivering virtual interrupts to
   ring 0 and synthesizing the same ring-3 entry contract;
2. make address-space operations and page faults single-entry guest-kernel
   operations instead of signal-mediated host round trips; and
3. reduce the trusted/privileged interface and validate every ring-3 request.

## Layout

- `gflux-r0/`: small no-std Rust x86-64 guest kernel;
- `gflux-r3/`: Flux/Linux port with a new `arch/gflux` backend;
- `gflux-env/`: Rust CLI for host checks and guest lifecycle management;
- `scripts/`: reproducible build, QEMU/KVM, and experiment entry points;
- `docs/`: architecture, protocol, source analysis, and milestone records.

## Current milestone

Milestone M0 establishes a clean repository and a measurable boot baseline.
GRUB loads `gflux-r0` as a Multiboot ELF; r0 enters long mode, initializes a
COM1 serial console, page tables, IDT, and local APIC, then starts each requested
vCPU through a low-memory INIT-SIPI trampoline. Every AP gets a private stack
and enters a pinned interruptible idle state; there is deliberately no
scheduler. Per-CPU state is copied from a linker template and selected through
`GS_BASE`, with `swapgs` preserving a separate CPL3 GS base. A real LAPIC IPI is
routed through the software-UINTR state machine into a CPL3 handler, returned
through a validated r0 fast gate, and measured with an in-guest TSC probe on
every multicore smoke run. ArceOS is a design reference, not a framework
dependency.

On `oslab-ar200ca-225h`:

```sh
./scripts/setup-host.sh      # one-time Ubuntu/Debian packages
make doctor
make test                  # deterministic TCG smoke test
GFLUX_ACCEL=kvm make run   # requires /dev/kvm access; sudo is supported below
GFLUX_QEMU_SUDO=1 GFLUX_ACCEL=kvm make run
GFLUX_QEMU_SUDO=1 GFLUX_ACCEL=kvm GFLUX_CPUS=4 make run
GFLUX_ACCEL=kvm GFLUX_CPUS=4 GFLUX_HOST_CPUS=4-7 make run
```

The original Flux repository is a read-only reference on `oslab-ar200ca-225h`
at `~/flux-sosp26-ae/flux` (`/mnt/u/tiankaifu/flux-sosp26-ae/flux`). Its complete
Linux tree is now imported in `gflux-r3`, with `arch/flux` copied directly to
`arch/gflux`. `make build-r3` compiles the Linux object through `ARCH=gflux`;
Linux guest boot still requires the remaining host-operation adapters and r0
loader. See `gflux-r3/GFLUX_BASELINE.md` and `gflux-r3/GFLUX.md` for provenance
and the actual port status.

The boot-image toolchain needs QEMU, GRUB's BIOS modules, `xorriso`, and
`mtools`; `setup-host.sh` installs these explicitly so a machine with only the
UEFI GRUB modules cannot silently produce an unusable SeaBIOS image.

When `GFLUX_HOST_CPUS` is set, `gflux-env` starts QEMU paused, discovers each
`CPU N/KVM` thread, pins vCPU N to the corresponding host CPU in the declared
list, and only then resumes the VM. The list length must exactly match
`GFLUX_CPUS`; list order defines the mapping.

Repeat the pinned bring-up microbenchmarks and emit CSV with:

```sh
GFLUX_CPUS=2 GFLUX_HOST_CPUS=4,5 GFLUX_BENCH_ITERATIONS=30 \
  ./scripts/bench-r0.sh > results.csv
```
