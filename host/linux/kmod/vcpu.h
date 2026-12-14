/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_VCPU_H
#define _GFLUX_VCPU_H

#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>
#include <gflux/linux/switcher.h>
#include "mm.h"

/* Registered until the owning context has removed all event sources.
 * The host task additionally keeps a notifier reference.
 */
struct gflux_vcpu {
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
	struct gflux_tag_hints *hints;
	struct gflux_mm_ctx *ctx;
	struct hrtimer timer;
	struct preempt_notifier notifier;
	refcount_t refs;
	bool released;
	struct irq_work dead;
	struct work_struct free;
};

int gflux_vcpu_init(void);
void gflux_vcpu_exit(void);

void gflux_vcpus_init(struct gflux_mm_ctx *ctx);
void gflux_vcpu_raise(struct gflux_vcpu *vcpu, unsigned int vector);
long gflux_vcpu_ioctl(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg);

void gflux_vcpu_release(struct gflux_vcpu *vcpu);
struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx);
#endif
