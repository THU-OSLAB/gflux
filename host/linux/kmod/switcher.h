/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into the active switcher on this host CPU. */
#define SW_STATE	8
#define SW_HOST_CR3	16
#define SW_APP_CR3	24
#define SW_SELF		32
#define SW_KEY		48
#define SW_RETAIN	56
#define SW_IN_APP	0
#define SW_SCRATCH	64
#define SW_IRET		(SW_SCRATCH + 8)
#define SW_IRET_END	(SW_IRET + 5 * 8)

#include "entry/frame.h"

#ifndef __ASSEMBLY__
#include "vcpu.h"

/* A tag borrows its root from the registry until eviction or teardown. */
struct gflux_tag {
	struct gflux_aspace *aspace;
	u64 generation;
};

DECLARE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);

/* IRQs are disabled from root selection through entry to the application. */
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
	/* Limit retained translations independently of the number of roots. */
	struct gflux_tag tags[12];
};

int gflux_switcher_init(void);
void gflux_switcher_exit(void);

/* The notifier and release IPI run with IRQs disabled. */
void gflux_vcpu_load(struct gflux_vcpu *vcpu);
void gflux_vcpu_unload(void *vcpu);
void gflux_switcher_prepare(u32 count, u32 key);
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end);
#endif

#endif
