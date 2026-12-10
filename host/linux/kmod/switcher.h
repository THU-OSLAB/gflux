/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into struct gflux_switcher_cpu, shared with switcher_entry.S. */
#define SW_IN_APP	0
#define SW_FLUSH	1
#define SW_STATE	8
#define SW_USER_CR3	16
#define SW_HOST_CR3	24
#define SW_SCRATCH	32
#define SW_SELF		40
#define SW_IRET_END	88

/* Offsets into struct gflux_thread_state. */
#define ST_FRAME_TOP	160
#define ST_R11		48
#define ST_CX		80
#define ST_IP		136
#define ST_FLAGS	144
#define ST_SP		152
#define ST_GSBASE	160
#define ST_EXIT		168
#define ST_VECTOR	176
#define ST_ERROR	184
#define ST_ADDRESS	192
#define ST_PENDING	200
#define ST_KERNEL_ENTRY	216
#define ST_KERNEL_SP	224
#define ST_KERNEL_GSBASE 232
#define ST_PUBLISH_COUNT 252

/* Values of enum gflux_exit used by switcher_entry.S. */
#define SW_EXIT_SYSCALL		1
#define SW_EXIT_EXCEPTION	2
#define SW_EXIT_EVENT		3

/* Stride of the application IDT stubs; switcher_entry.S pads to it. */
#define SW_STUB_SIZE	64
#define SW_IRQ_LANDING	40
#define SW_IRQ_TRAMP	56

#ifndef __ASSEMBLY__
#include <linux/hrtimer.h>
#include <linux/irq_work.h>
#include <linux/preempt.h>
#include <linux/refcount.h>
#include <linux/workqueue.h>
#include <asm/desc_defs.h>
#include <asm/pgtable_types.h>
#include <gflux/linux/switcher.h>
#include "mm/aspace.h"

struct gflux_mm_ctx;

/*
 * Per-CPU switcher state. While a host thread is scheduled on this CPU its
 * state page and application page table are loaded here, together with the
 * switcher's SYSCALL entry. Written with interrupts disabled.
 */
struct gflux_switcher_cpu {
	/* Set while the application runs on this CPU. */
	u8 in_app;
	/* Load user_cr3 without CR3_NOFLUSH on the next entry. */
	u8 flush;
	struct gflux_thread_state *state;
	unsigned long user_cr3;
	/* Host CR3 to restore when the application stops. */
	unsigned long host_cr3;
	unsigned long scratch;
	struct gflux_switcher_cpu *self;
	/* IRET frame staged on the way to the application or guest kernel. */
	unsigned long iret[5];
	/* Application page table of the loaded host thread. */
	struct gflux_aspace *aspace;
	struct gflux_thread *thread;
};

/*
 * Switcher half of a host thread. Referenced by its context and, through the
 * preempt notifier, by the host task until the task is dead.
 */
struct gflux_thread {
	refcount_t refs;
	bool released;
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
	unsigned long user_cr3;
	struct gflux_aspace *aspace;
	struct gflux_mm_ctx *ctx;
	struct gflux_shadow_reserve reserve;
	struct hrtimer timer;
	struct preempt_notifier notifier;
	struct irq_work dead;
	struct work_struct free;
};

int gflux_switcher_init(void);
void gflux_switcher_exit(void);
/*
 * Give an application page table the cloned CPU entry area path whose IDT page
 * is the switcher's. Called after the kernel half has been cloned into root.
 */
void gflux_switcher_aspace_init(pgd_t *root);
int gflux_thread_register(struct gflux_mm_ctx *ctx, unsigned long state);
void gflux_thread_release(struct gflux_thread *thread);
void gflux_thread_raise(struct gflux_thread *thread, unsigned int vector);
void gflux_thread_set_aspace(struct gflux_thread *thread, struct gflux_aspace *aspace);
struct gflux_thread *gflux_current_thread(struct gflux_mm_ctx *ctx);
void gflux_switcher_publish(u32 count);
long gflux_thread_halt(struct gflux_mm_ctx *ctx);
long gflux_thread_post(struct gflux_mm_ctx *ctx, unsigned long arg);
long gflux_thread_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns);
void gflux_switcher_flush(struct gflux_aspace *aspace);
#endif

#endif
