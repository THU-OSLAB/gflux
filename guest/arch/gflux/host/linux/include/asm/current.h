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

struct tls_pcpu {
	union {
		struct {
			struct task_struct *current_task;
			unsigned long stack_top;
			unsigned long irq_stack_top;
			int preempt_count;
			int cpu_number;
			int current_proc_key;
			int host_tid;
			unsigned long host_fsbase;
			u8 __reserved0;
			bool in_kernel;
			unsigned int env_syscall_depth;
			/* Live host signal frames belong to the CPU pthread. */
			unsigned int host_signal_depth;
		};
		u8 pad0[64];
	};
	union {
		struct {
			/* State page shared with the host module's switcher. */
			struct gflux_thread_state *thread_state;
			/* Guest interrupt flag; pending events wait while it is clear. */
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

static __always_inline int current_proc_key(void)
{
	return this_cpu_read(tls_pcpu.current_proc_key);
}

#endif /* __ASSEMBLY__ */

#endif /* _ASM_X86_CURRENT_H */
