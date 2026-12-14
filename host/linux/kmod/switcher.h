/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into the active switcher on this host CPU. */
#define SW_STATE	8
#define SW_HOST_CR3	16
#define SW_ACTIVE	24
#define SW_SELF		32
#define SW_ROOTS	64
#define SW_ROOT_COUNT	8
#define SW_ROOT_SHIFT	5
#define ROOT_CR3	0
#define ROOT_KEY	8
#define SW_RETAIN	56
#define SW_IN_APP	0
#define SW_SCRATCH	(SW_ROOTS + (SW_ROOT_COUNT << SW_ROOT_SHIFT))
#define SW_IRET		(SW_SCRATCH + 8)
#define SW_IRET_END	(SW_IRET + 5 * 8)

#include "entry/frame.h"

#ifndef __ASSEMBLY__
#include "vcpu.h"

/* Only a loaded vCPU owns these slots. */
struct gflux_root {
	unsigned long cr3;
	unsigned long key;
	struct gflux_aspace *aspace;
} __aligned(1 << SW_ROOT_SHIFT);

DECLARE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);

/*
 * Host CPU register cache and entry scratch. Rebuilt on schedule-in and
 * ASPACE_BIND with IRQs disabled. Only the binding survives CPU migration.
 */
struct gflux_switcher_cpu {
	u8 in_app;
	struct gflux_thread_state *state;
	unsigned long host_cr3;
	struct gflux_root *active;
	struct gflux_switcher_cpu *self;
	struct gflux_vcpu *vcpu;
	u8 next_root;
	unsigned long retain;
	struct gflux_root roots[SW_ROOT_COUNT];
	unsigned long scratch;
	unsigned long iret[5];
};

int gflux_switcher_init(void);
void gflux_switcher_exit(void);

/* The notifier and release IPI run with IRQs disabled. */
void gflux_vcpu_load(struct gflux_vcpu *vcpu);
void gflux_vcpu_unload(void *vcpu);
struct gflux_aspace *gflux_vcpu_set_aspace(struct gflux_vcpu *vcpu,
					 struct gflux_aspace *aspace);
void gflux_switcher_publish(u32 count);
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end);
#endif

#endif
