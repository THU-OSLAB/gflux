/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_VCPU_H
#define _GFLUX_VCPU_H

#include <linux/cache.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>
#include <gflux/switcher.h>
#include "mm.h"

/*
 * One registered host thread serving a guest CPU.
 *
 * Ownership: the owning context holds one refcount until gflux_mm_release(),
 * and the host task holds a second refcount via its preempt_notifier until
 * TASK_DEAD (or self-release). Cross-CPU callers (gflux_vcpu_raise) read only
 * the read-mostly prefix; timer/notifier/teardown state sits on a separate
 * cache line to avoid false sharing with remote kicks.
 */
struct gflux_vcpu {
	/* Read-mostly fields set at registration; read by remote kicks and sched_in. */
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
	struct gflux_mm_ctx *ctx;
	bool released;

	/* Mutable per-vCPU timer, scheduling notifier, and teardown state. */
	struct hrtimer timer ____cacheline_aligned_in_smp;
	struct preempt_notifier notifier;
	refcount_t refs;
	struct irq_work dead;
	struct work_struct free;
} ____cacheline_aligned_in_smp;

int gflux_vcpu_init(void);
void gflux_vcpu_exit(void);

void gflux_vcpus_init(struct gflux_mm_ctx *ctx);
void gflux_vcpu_raise(struct gflux_vcpu *vcpu, unsigned int vector);
long gflux_vcpu_ioctl(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg);

void gflux_vcpu_release(struct gflux_vcpu *vcpu);
struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx);
#endif
