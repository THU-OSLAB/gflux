/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into struct gflux_switcher_cpu, shared with switcher.S. */
#define SW_HOST_RSP	0
#define SW_HOST_CR3	8
#define SW_HOST_LSTAR	16
#define SW_USER_CR3	24
#define SW_FRAME_TOP	32
#define SW_SCRATCH	40
#define SW_EXIT		48
#define SW_VECTOR	56
#define SW_ERROR	64
#define SW_ADDRESS	72
#define SW_HOST_IDT	96
#define SW_USER_IDT	112

/* Values of enum gflux_exit used by switcher.S. */
#define SW_EXIT_SYSCALL		1
#define SW_EXIT_EXCEPTION	2

/* Bytes of user registers below frame_top: struct gflux_user_frame up to sp. */
#define SW_FRAME_REGS	160
/* Each IDT stub is padded to this size. */
#define SW_STUB_SIZE	64

#ifndef __ASSEMBLY__
#include <linux/hrtimer.h>
#include <asm/desc_defs.h>
#include <gflux/linux/switcher.h>

struct gflux_mm_ctx;
struct gflux_host_thread_mm;

/*
 * Per-CPU switcher state, like a VMCS for the application world.
 * Written by the run loop with interrupts disabled; read by switcher.S.
 */
struct gflux_switcher_cpu {
	unsigned long host_rsp;
	unsigned long host_cr3;
	unsigned long host_lstar;
	unsigned long user_cr3;
	/* Address just above frame.sp; exits push the user registers below it. */
	unsigned long frame_top;
	unsigned long scratch;
	unsigned long exit;
	unsigned long vector;
	unsigned long error;
	unsigned long address;
	/* Application page table loaded while this CPU is in the world. */
	struct mm_struct *user_mm;
	struct desc_ptr host_idt __aligned(16);
	struct desc_ptr user_idt __aligned(16);
};

/*
 * Switcher half of a host thread: its state page and its guest clock event.
 * Freed with the context, after every host thread of the process is gone.
 */
struct gflux_thread {
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
	struct hrtimer timer;
};

int gflux_switcher_init(void);
int gflux_thread_register(struct gflux_mm_ctx *ctx, unsigned long state);
void gflux_thread_release(struct gflux_thread *thread);
long gflux_thread_run(struct gflux_mm_ctx *ctx);
long gflux_thread_halt(struct gflux_mm_ctx *ctx);
long gflux_thread_post(struct gflux_mm_ctx *ctx, unsigned long arg);
long gflux_thread_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns);

void gflux_switcher_enter(void);
void gflux_switcher_flush(struct mm_struct *user_mm);
void gflux_switcher_host_interrupt(unsigned long handler);
#endif

#endif
