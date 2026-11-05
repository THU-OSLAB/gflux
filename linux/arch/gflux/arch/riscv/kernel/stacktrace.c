// SPDX-License-Identifier: GPL-2.0
#include <linux/kernel.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>
#include <linux/stacktrace.h>
#include <linux/uaccess.h>
#include <asm/processor.h>

/* LP64D's frame pointer is the CFA, immediately above the saved FP and RA. */
struct stack_frame {
	unsigned long fp;
	unsigned long ra;
};

typedef bool (*consume_frame_fn)(void *data, unsigned long address);

static void walk_frames(unsigned long fp, unsigned long low, unsigned long high,
			consume_frame_fn consume, void *data)
{
	struct stack_frame frame;

	while (IS_ALIGNED(fp, 16) && fp >= low && fp <= high &&
	       fp - low >= sizeof(frame)) {
		if (copy_from_kernel_nofault(&frame,
					     (void *)(fp - sizeof(frame)),
					     sizeof(frame)))
			break;
		if (!frame.ra || !consume(data, frame.ra) || frame.fp <= fp)
			break;
		fp = frame.fp;
	}
}

static void walk_task(struct task_struct *task, consume_frame_fn consume,
		      void *data)
{
	unsigned long fp, low, high;

	if (!task || task == current) {
		fp = (unsigned long)__builtin_frame_address(0);
		low = fp - sizeof(struct stack_frame);
		high = task_stack_top(current);
		/* Early bootstrap runs on a native host stack before task stacks. */
		if (low < (unsigned long)task_stack_page(current) ||
		    low >= high)
			high = low + THREAD_SIZE;
	} else {
		/* The caller must pin the inactive task's stack while walking it. */
		fp = task->thread.s[0];
		low = task->thread.sp;
		high = task_stack_top(task);
	}
	walk_frames(fp, low, high, consume, data);
}

struct print_trace {
	const char *level;
	unsigned int count;
};

static bool print_frame(void *data, unsigned long address)
{
	struct print_trace *trace = data;

	printk("%s #%02u [<%016lx>] %pS\n", trace->level, trace->count++,
	       address, (void *)address);
	return true;
}

void show_stack(struct task_struct *task, unsigned long *sp, const char *loglvl)
{
	struct print_trace trace = { .level = loglvl };

	printk("%s Call Trace:\n", loglvl);
	walk_task(task, print_frame, &trace);
}

void show_regs(struct pt_regs *regs)
{
	static const char *const names[] = {
		"epc", "ra", "sp",  "gp",  "tp", "t0", "t1", "t2",
		"s0",  "s1", "a0",  "a1",  "a2", "a3", "a4", "a5",
		"a6",  "a7", "s2",  "s3",  "s4", "s5", "s6", "s7",
		"s8",  "s9", "s10", "s11", "t3", "t4", "t5", "t6",
	};
	const unsigned long *values = (const void *)&regs->user;
	unsigned int i;

	show_regs_print_info(KERN_DEFAULT);
	for (i = 0; i < ARRAY_SIZE(names); i += 4)
		printk("%-3s: %016lx %-3s: %016lx %-3s: %016lx %-3s: %016lx\n",
		       names[i], values[i], names[i + 1], values[i + 1],
		       names[i + 2], values[i + 2], names[i + 3],
		       values[i + 3]);
	printk("status: %016lx cause: %016lx badaddr: %016lx\n", regs->status,
	       regs->cause, regs->badaddr);
}

#ifdef CONFIG_STACKTRACE
static bool save_frame(void *data, unsigned long address)
{
	struct stack_trace *trace = data;

	if (trace->skip) {
		trace->skip--;
		return true;
	}
	if (trace->nr_entries == trace->max_entries)
		return false;
	trace->entries[trace->nr_entries++] = address;
	return true;
}

void save_stack_trace(struct stack_trace *trace)
{
	walk_task(current, save_frame, trace);
}

void save_stack_trace_tsk(struct task_struct *task, struct stack_trace *trace)
{
	walk_task(task, save_frame, trace);
}

void save_stack_trace_regs(struct pt_regs *regs, struct stack_trace *trace)
{
	if (!user_mode(regs))
		walk_frames(regs->s0, regs->sp, task_stack_top(current),
			    save_frame, trace);
}
#endif
