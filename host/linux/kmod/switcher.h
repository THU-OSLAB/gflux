/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _GFLUX_KMOD_SWITCHER_H
#define _GFLUX_KMOD_SWITCHER_H

/* Offsets into the active switcher on this host CPU. */
#ifdef CONFIG_RING2
#define SW_HOST_CR3	16
#define SW_TRAMP	0
#define SW_TRAMP_SP	56
#define SW_SCRATCH	4096
#define SW_IRET		4104
#define SW_SELF		32
#define SW_VCPU		48
#define SW_VA_SHIFT	64
#define SW_RETAIN	72
#define SW_ACTIVE	24
#define SW_ROOTS	96
#define SW_ROOT_COUNT	8
#define SW_PTE_BATCH	0x100047
#define SW_ROOT_SHIFT	5
#define ROOT_CR3	0
#define ROOT_KEY	8
#else
#define SW_IN_APP	0
#define SW_FLUSH	1
#define SW_USER_CR3	16
#define SW_HOST_CR3	24
#define SW_SCRATCH	32
#define SW_SELF		40
#define SW_IRET		48
#define SW_VCPU		96
#define SW_GUEST_CR3	24
#endif
#define SW_STATE	8
#define SW_IRET_END	(SW_IRET + 5 * 8)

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
/* The guest-owned in_app flag in struct gflux_thread_state. */
#define ST_IN_APP	1032

/* Offsets into struct gflux_vcpu, shared with ring2/entry.S. */
#define VCPU_CALL_SP	0
#define VCPU_CALL_IP	8
#define VCPU_CALL_FLAGS	16
#define VCPU_IRQ	24
#define TRAP_GPRS	15
#define TRAP_WORDS	(TRAP_GPRS + 7)
#define VCPU_IRQ_VECTOR	(VCPU_IRQ + TRAP_GPRS * 8)

/* Values of enum gflux_exit used by the switcher entries. */
#define SW_EXIT_SYSCALL		1
#define SW_EXIT_EXCEPTION	2
#define SW_EXIT_EVENT		3

/* Stride of the application IDT stubs; each entry.S pads to it. */
#define SW_STUB_SIZE	128
#define SW_IRQ_LANDING	96
#define SW_IRQ_TRAMP	104

#ifndef __ASSEMBLY__
#include <linux/completion.h>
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

#ifdef CONFIG_RING2
/* Immutable under the guest root. Only a loaded vCPU owns these slots. */
struct gflux_root {
	unsigned long cr3;
	unsigned long key;
	struct gflux_aspace *aspace;
} __aligned(1 << SW_ROOT_SHIFT);

DECLARE_PER_CPU(struct gflux_switcher_cpu, gflux_switcher_cpu);
#else
DECLARE_PER_CPU_ALIGNED(struct gflux_switcher_cpu, gflux_switcher_cpu);
#endif

/*
 * Host CPU register cache and entry scratch. Rebuilt on schedule-in and
 * ASPACE_BIND with IRQs disabled. Only the binding survives CPU migration.
 */
struct gflux_switcher_cpu {
#ifdef CONFIG_RING2
	unsigned long tramp;
	struct gflux_thread_state *state;
	unsigned long host_cr3;
	/* Recovered from hardware CR3 on each guest-to-host transition. */
	struct gflux_root *active;
#else
	u8 in_app;
	u8 flush;
	struct gflux_thread_state *state;
	unsigned long user_cr3;
	/* The guest kernel runs in the host mm. Save its return CR3 once. */
	union {
		unsigned long host_cr3;
		unsigned long guest_cr3;
	};
	unsigned long scratch;
	struct gflux_switcher_cpu *self;
	unsigned long iret[5];
	struct gflux_aspace *aspace;
#endif
#ifdef CONFIG_RING2
	struct gflux_switcher_cpu *self;
	struct gflux_aspace *guest;
#endif
	struct gflux_vcpu *vcpu;
#ifdef CONFIG_RING2
	unsigned long tramp_sp;
	u8 va_shift;
	bool restore_pge;
	u8 next_root;
	unsigned long retain;
	struct desc_ptr host_gdt;
	struct gflux_root roots[SW_ROOT_COUNT];
	/* Only this second page is writable under the guest root. */
	unsigned long scratch __aligned(PAGE_SIZE);
	unsigned long iret[5];
#endif
};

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

/*
 * A vCPU owns its state page. In ring2 its aspace reference moves into
 * the CPU's root slots while it runs and back on schedule-out. Its host task holds a
 * second reference to the vCPU for the lifetime of the preempt notifier.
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
	refcount_t refs;
	bool released;
	struct task_struct *task;
	struct page *page;
	struct gflux_thread_state *state;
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

#ifdef CONFIG_RING2
extern gate_desc gflux_switcher_idt[];
int gflux_ring2_init(void);
int gflux_entry_map(struct gflux_mm_ctx *ctx);
int gflux_entry_map_state(struct gflux_mm_ctx *ctx, struct page *page);
void gflux_entry_unmap(struct gflux_mm_ctx *ctx);
void gflux_ring2_load_gdt(struct gflux_switcher_cpu *sw);
bool gflux_ring2_guest_trap_handler(struct gflux_vcpu *vcpu, struct gflux_trap_frame *frame,
				    unsigned long address);
#endif
/*
 * Give an application page table the cloned CPU entry area path whose IDT page
 * is the switcher's. Called after the kernel half has been cloned into root.
 */
void gflux_switcher_aspace_init(pgd_t *root);
int gflux_vcpu_register(struct gflux_mm_ctx *ctx, unsigned long state);
void gflux_vcpu_release(struct gflux_vcpu *vcpu);
void gflux_vcpu_raise(struct gflux_vcpu *vcpu, unsigned int vector);
struct gflux_aspace *gflux_vcpu_set_aspace(struct gflux_vcpu *vcpu,
					 struct gflux_aspace *aspace);
struct gflux_vcpu *gflux_current_vcpu(struct gflux_mm_ctx *ctx);
void gflux_switcher_publish(u32 count);
long gflux_vcpu_halt(struct gflux_mm_ctx *ctx);
long gflux_vcpu_post(struct gflux_mm_ctx *ctx, unsigned long arg);
long gflux_vcpu_timer_set(struct gflux_mm_ctx *ctx, unsigned long ns);
void gflux_switcher_flush(struct gflux_aspace *aspace, unsigned long start, unsigned long end);
#endif

#endif
