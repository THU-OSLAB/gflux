// SPDX-License-Identifier: GPL-2.0-only
#include <linux/kernel.h>
#include <linux/sched/debug.h>
#include <linux/bug.h>
#include <linux/stacktrace.h>
#include <linux/sched/task_stack.h>

#include <asm/switch_to.h>
#include <asm/thread_info.h>
#include <asm/kdebug.h>

#ifdef CONFIG_PRINTK
#if defined(CONFIG_FRAME_POINTER) && !defined(__s390__)
/*
 * Stack frame layout with frame pointers enabled. It should work all
 * architectures gflux supports, including arm, aarch64, i386, powerpc and x86_64.
 *
 * FIXME: update for s390
 */
struct stack_frame {
	struct stack_frame *next_frame;
	unsigned long return_address;
};

void show_stack(struct task_struct *task, unsigned long *sp, const char *loglvl)
{
	unsigned int cnt = 0;
	unsigned long addr;
	struct stack_frame *frame = __builtin_frame_address(0), *stack = frame;

	if (task != NULL)
		return;

	printk("%s Call Trace:\n", loglvl);

	while (stack && stack - frame <= THREAD_SIZE) {
		addr = stack->return_address;
		printk("%s #%02d [<0x%016lx>] %pS\n", loglvl, cnt++, addr,
		       (void *)addr);
		if (stack == stack->next_frame)
			break;
		stack = stack->next_frame;
	}
}
#else
void show_stack(struct task_struct *task, unsigned long *sp, const char *loglvl)
{
	unsigned int cnt = 0;
	unsigned long addr = 0;
	unsigned long *stack = &addr;

	if (task != NULL)
		return;

	printk("%s Call Trace:\n", loglvl);

	while (((long)stack & (THREAD_SIZE - 1)) != 0) {
		addr = *stack++;
		if (!__kernel_text_address(addr))
			continue;
		printk("%s #%02d [<0x%016lx>] %pS\n", loglvl, cnt++, addr,
		       (void *)addr);
	}
}
#endif
#endif

void show_regs(struct pt_regs *regs)
{
	/* Only inspect the saved frame; an exception can itself be caused by a
	 * corrupt stack or application-selected pointer. Do not dereference it.
	 */
	pr_emerg("RIP: %016llx %pS RSP: %016llx FLAGS: %016llx user=%u\n",
		 regs->ip, (void *)regs->ip, regs->sp, regs->flags, user_mode(regs));
	pr_emerg("RAX: %016llx RBX: %016llx RCX: %016llx RDX: %016llx\n",
		 regs->ax, regs->bx, regs->cx, regs->dx);
	pr_emerg("RSI: %016llx RDI: %016llx RBP: %016llx ORIG_AX: %016llx\n",
		 regs->si, regs->di, regs->bp, regs->orig_ax);
	pr_emerg("R8:  %016llx R9:  %016llx R10: %016llx R11: %016llx\n",
		 regs->r8, regs->r9, regs->r10, regs->r11);
	pr_emerg("R12: %016llx R13: %016llx R14: %016llx R15: %016llx\n",
		 regs->r12, regs->r13, regs->r14, regs->r15);
}

#ifdef CONFIG_STACKTRACE
static void trace_frames(struct task_struct *task, unsigned long frame,
			 struct stack_trace *trace)
{
	unsigned long low = (unsigned long)task_stack_page(task);
	unsigned long high = task_stack_top(task);
	unsigned int walked = 0;

	if (!IS_ENABLED(CONFIG_FRAME_POINTER))
		return;
	/* The saved bp/return-address pair uses the same SysV frame layout as
	 * ordinary C. Stop at encoded pt_regs frames, cycles, and stack bounds;
	 * never follow application frame pointers or an unchecked pointer.
	 */
	while (frame >= low && frame <= high - 2 * sizeof(unsigned long) &&
	       !(frame & (sizeof(unsigned long) - 1)) &&
	       walked++ < THREAD_SIZE / (2 * sizeof(unsigned long)) &&
	       trace->nr_entries < trace->max_entries) {
		unsigned long *record = (void *)frame;
		unsigned long next = READ_ONCE(record[0]);
		unsigned long address = READ_ONCE(record[1]);

		if (__kernel_text_address(address)) {
			if (trace->skip)
				trace->skip--;
			else
				trace->entries[trace->nr_entries++] = address;
		}
		if (next <= frame)
			break;
		frame = next;
	}
}

void save_stack_trace(struct stack_trace *trace)
{
	trace_frames(current, (unsigned long)__builtin_frame_address(0), trace);
}

void save_stack_trace_tsk(struct task_struct *task, struct stack_trace *trace)
{
	unsigned long flags, sp, low, high;

	if (task == current) {
		save_stack_trace(trace);
		return;
	}
	if (!try_get_task_stack(task))
		return;
	/* A sleeping task's switch frame is stable while wakeup is excluded.
	 * Do not pretend the stale saved frame describes a running task.
	 */
	raw_spin_lock_irqsave(&task->pi_lock, flags);
	if (READ_ONCE(task->__state) == TASK_RUNNING)
		goto unlock;
#ifdef CONFIG_SMP
	if (READ_ONCE(task->on_cpu))
		goto unlock;
#endif
	sp = READ_ONCE(task->thread.sp);
	low = (unsigned long)task_stack_page(task);
	high = task_stack_top(task);
	if (sp >= low && sp <= high - sizeof(struct inactive_task_frame))
		trace_frames(task, sp + offsetof(struct inactive_task_frame, bp), trace);
unlock:
	raw_spin_unlock_irqrestore(&task->pi_lock, flags);
	put_task_stack(task);
}
#endif
