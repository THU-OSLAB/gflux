/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_GFLUX_COPY_BENCH_H
#define _UAPI_GFLUX_COPY_BENCH_H
#include <linux/ioctl.h>
#include <linux/types.h>

/* Scratch-buffer experiment, not a production copy-selection interface. */
#define GFLUX_COPY_REP 0
#define GFLUX_COPY_SCALAR 1
#define GFLUX_COPY_SSE 2
#define GFLUX_COPY_AVX 3
#define GFLUX_COPY_APP 0
#define GFLUX_COPY_KTHREAD 1
struct gflux_copy_bench {
	__u32 method, length, batch, offset;
	__u32 context, cold;
	__u64 cycles, guard_cycles, tsc_hz;
	__u32 fpu_save, r3cpu;
};
#define GFLUX_COPY_BENCH _IOWR('G', 0x20, struct gflux_copy_bench)
_Static_assert(sizeof(struct gflux_copy_bench) == 56, "copy experiment ABI");
#endif
