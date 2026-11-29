/* SPDX-License-Identifier: GPL-2.0 */
/* The guest gets the current task from its own per-CPU layout. */
#ifndef _ASM_X86_CURRENT_H
#define _ASM_X86_CURRENT_H

#include <linux/compiler.h>

#ifndef __ASSEMBLY__

#include <linux/cache.h>

#include <asm/percpu.h>

struct task_struct;
struct thread_struct;

struct gflux_irq_entry_scratch {
	unsigned long rax;
	unsigned long r10;
	unsigned long r11;
	unsigned long hw_rsp;
	unsigned long fsbase;
	unsigned long __reserved;
	unsigned long rsi;
	/* Left in the third cache line for the per-CPU entry stack. */
	unsigned long reserved[1];
};
static_assert(sizeof(struct gflux_irq_entry_scratch) == 64);

struct tls_pcpu {
	union {
		struct {
			struct task_struct *current_task;
			unsigned long stack_top;
			int preempt_count;
			int cpu_number;
			bool in_kernel;
		};
		u8 pad0[64];
	};
	union {
		struct {
			unsigned long irq_entry_busy;
		};
		u8 pad1[64];
	};
	struct gflux_irq_entry_scratch irq_entry;
};
static_assert(sizeof(struct tls_pcpu) == 64 * 3);

DECLARE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu);

static __always_inline struct task_struct *get_current(void)
{
	return this_cpu_read(tls_pcpu.current_task);
}

#define current get_current()

#endif /* __ASSEMBLY__ */

#endif /* _ASM_X86_CURRENT_H */
