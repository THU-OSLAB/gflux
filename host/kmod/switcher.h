/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into struct gflux_switcher_cpu on the executing host CPU. */
#define SW_IN_APP	0
#define SW_STATE	8
#define SW_HOST_CR3	16
#define SW_APP_CR3	24
#define SW_SELF		32
#define SW_KEY		48
#define SW_RETAIN	56
#define SW_SCRATCH	64
#define SW_IRET		(SW_SCRATCH + 8)
#define SW_IRET_END	(SW_IRET + 5 * 8)

/* Number of per-CPU application PCID slots managed by the switcher. */
#define GFLUX_PCID_TAGS 12

#include "entry/frame.h"

#ifndef __ASSEMBLY__
#include <linux/cache.h>
#include "vcpu.h"

/*
 * One retained PCID slot on a host CPU.
 *
 * `aspace` is borrowed without a kref: destruction sets `aspace->destroyed`
 * and synchronously clears every CPU's matching slot via IPI before freeing.
 * `generation` records the last TLB generation known clean in this PCID.
 */
struct gflux_tag {
	struct gflux_aspace *aspace;
	u64 generation;
};

DECLARE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);

/*
 * Per-CPU switcher state accessed from assembly and IRQ-off C helpers.
 *
 * Ownership: mutated only on the local CPU with IRQs disabled (sched_in,
 * sched_out, RUN prepare, or flush IPI). Remote CPUs read `vcpu`, `active`,
 * and `tags[].aspace` locklessly in gflux_switcher_uses() to decide IPI targets.
 * The first 64 bytes hold every field read on the direct SYSCALL/RUN fast path.
 */
struct gflux_switcher_cpu {
	u8 in_app;
	struct gflux_thread_state *state;
	unsigned long host_cr3;
	unsigned long app_cr3;
	struct gflux_switcher_cpu *self;
	struct gflux_vcpu *vcpu;
	u32 key;
	unsigned long retain;
	unsigned long scratch;
	unsigned long iret[5];
	/* Borrowed until switch, unload or the synchronous destruction IPI. */
	struct gflux_aspace *active;
	u32 tag_index;
	/* Retained PCID assignments for recent application roots on this CPU. */
	struct gflux_tag tags[GFLUX_PCID_TAGS];
} ____cacheline_aligned_in_smp;

int gflux_switcher_init(void);
void gflux_switcher_exit(void);

/* The notifier and release IPI run with IRQs disabled. */
void gflux_vcpu_load(struct gflux_vcpu *vcpu);
void gflux_vcpu_unload(void *vcpu);
void gflux_switcher_prepare(u32 count, u32 key);
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end);
#endif

#endif
