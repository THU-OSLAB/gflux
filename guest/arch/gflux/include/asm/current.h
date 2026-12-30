/* SPDX-License-Identifier: GPL-2.0 */
/* Per-CPU execution state accessed through GS. */
#ifndef _ASM_X86_CURRENT_H
#define _ASM_X86_CURRENT_H

#include <linux/compiler.h>

#ifndef __ASSEMBLY__

#include <linux/cache.h>
#include <asm/percpu.h>

struct gflux_thread_state;
struct task_struct;

/*
 * Two cachelines per guest CPU (CPU-private; only modified by the owning host
 * thread or during CPU bring-up before the secondary starts):
 *   line 0: task/scheduler hot fields updated on context switch and preempt ops
 *   line 1: host switcher state page pointer and guest IRQ enable flag
 */
struct tls_pcpu {
	union {
		struct {
			struct task_struct *current_task;
			unsigned long stack_top;
			int preempt_count;
			int cpu_number;
			/* FS base of this CPU's host thread, for host code. */
			unsigned long host_fsbase;
		};
		u8 pad0[64];
	};
	union {
		struct {
			/* State page shared with the host module's switcher. */
			struct gflux_thread_state *thread_state;
			/* Guest interrupt flag; pending events wait while clear. */
			unsigned long irq_enabled;
		};
		u8 pad1[64];
	};
};
static_assert(sizeof(struct tls_pcpu) == 64 * 2);

DECLARE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu);

static __always_inline struct task_struct *get_current(void)
{
	return this_cpu_read(tls_pcpu.current_task);
}

#define current get_current()

#endif /* __ASSEMBLY__ */

#endif /* _ASM_X86_CURRENT_H */
