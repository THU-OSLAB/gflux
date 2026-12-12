/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_VCPU_H
#define _GFLUX_VCPU_H

/* Offsets into struct gflux_vcpu, shared with entry/ring2.S. */
#define VCPU_CALL_SP	0
#define VCPU_CALL_IP	8
#define VCPU_CALL_FLAGS	16
#define VCPU_IRQ	24
#define TRAP_GPRS	15
#define TRAP_WORDS	(TRAP_GPRS + 7)
#define VCPU_IRQ_VECTOR	(VCPU_IRQ + TRAP_GPRS * 8)

#ifndef __ASSEMBLY__
#include <linux/completion.h>
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/workqueue.h>
#include <gflux/linux/switcher.h>
#include "mm.h"

#ifdef CONFIG_RING2
struct gflux_guest_trap {
	unsigned long vector, error;
	unsigned long ip, cs, flags, sp, ss;
};

struct gflux_trap_frame {
	unsigned long gprs[TRAP_GPRS];
	struct gflux_guest_trap trap;
};
#endif

/* Registered until the owning context has removed all event sources.
 * On shadow the host task additionally keeps a notifier reference.
 */
struct gflux_vcpu {
#ifdef CONFIG_RING2
	/* A host call may sleep or replace the binding before returning. */
	struct {
		unsigned long sp;
		unsigned long ip;
		unsigned long flags;
	} host_call;
	/* An IRQ can interrupt CPL2 at any instruction, including the last
	 * steps before IRETQ. The trampoline must restore every register.
	 */
	struct gflux_trap_frame irq;
	struct completion trap_done;
#endif
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
	struct gflux_aspace *aspace;
	struct gflux_mm_ctx *ctx;
	struct hrtimer timer;
	struct preempt_notifier notifier;
	struct gflux_vcpu_binding binding;
	struct irq_work dead;
	struct work_struct free;
};

int gflux_vcpu_init(void);
void gflux_vcpu_exit(void);
extern struct workqueue_struct *gflux_vcpu_reaper;

/* Register and unregister on the host thread, with preemption disabled. */
void gflux_vcpu_start(struct gflux_vcpu *vcpu);
void gflux_vcpu_stop(struct gflux_vcpu *vcpu);
bool gflux_next_vcpu(struct task_struct *next);
void gflux_vcpus_init(struct gflux_mm_ctx *ctx);
struct gflux_vcpu *gflux_vcpu_alloc(struct gflux_mm_ctx *ctx, unsigned long state);
void gflux_vcpu_free_state(struct gflux_vcpu *vcpu);
void gflux_vcpu_raise(struct gflux_vcpu *vcpu, unsigned int vector);
long gflux_vcpu_ioctl(struct gflux_mm_ctx *ctx, unsigned int cmd, unsigned long arg);

/* The selected mm backend installs its CPU state with IRQs disabled. */
void gflux_vcpu_load(struct gflux_vcpu *vcpu);
void gflux_vcpu_unload(struct gflux_vcpu *vcpu, struct task_struct *next);
struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx);
int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state);
#endif
#endif
