# Host vCPU pinning

Performance runs must use one dedicated host CPU per gflux-r0 vCPU. Merely
passing `-smp N` to QEMU does not establish this invariant: Linux may migrate
the QEMU vCPU threads, adding scheduler delay to IPI and page-fault samples.

`gflux-env run-r0 --cpus N --host-cpus LIST` starts QEMU with `-S`, discovers
the `CPU N/KVM` or `CPU N/TCG` thread IDs under `/proc`, calls
`sched_setaffinity` for each one-to-one mapping, and sends `cont` through a
private Unix monitor socket only after every binding succeeds. QEMU receives a
parent-death signal configuration so an interrupted CLI does not leave an
unmanaged VM behind.

The CPU-list order is significant. For example, `--cpus 3 --host-cpus 8,10,12`
maps vCPU0→CPU8, vCPU1→CPU10, and vCPU2→CPU12. Duplicate CPUs and count
mismatches are rejected.

