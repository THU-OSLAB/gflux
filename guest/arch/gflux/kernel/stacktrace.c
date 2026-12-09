// SPDX-License-Identifier: GPL-2.0-only
/*
 * Guest kernel stack walking.
 *
 * The guest kernel is built with frame pointers: every frame record holds the
 * caller's frame pointer followed by the return address into the caller. The
 * scheduler switches tasks through the shared __switch_to_asm(), which saves
 * the callee-saved registers, including the frame pointer, on the task stack;
 * thread_struct.sp points at that inactive_task_frame while the task is not
 * running. A sleeping task is therefore walked from the frame pointer saved in
 * its inactive task frame.
 */
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/debug.h>
#include <linux/sched/task_stack.h>
#include <linux/stacktrace.h>

#include <asm/ptrace.h>
#include <asm/stacktrace.h>
#include <asm/switch_to.h>
#include <asm/thread_info.h>

#define FRAME_HEADER_SIZE (2 * sizeof(unsigned long))

/*
 * Walk the frame-pointer chain from @frame and hand every return address in
 * guest kernel text to @consume_entry. Frames are confined to the task's
 * kernel stack so a corrupt or stale frame pointer cannot make the walker
 * dereference arbitrary memory.
 */
static void walk_stack_frames(struct task_struct *task, unsigned long frame,
			      stack_trace_consume_fn consume_entry, void *cookie)
{
	unsigned long low = (unsigned long)task_stack_page(task);
	unsigned long high = task_stack_top(task);

	for (;;) {
		unsigned long next, addr;

		if (frame < low || frame > high - FRAME_HEADER_SIZE ||
		    (frame & (sizeof(unsigned long) - 1)))
			return;

		next = READ_ONCE(((unsigned long *)frame)[0]);
		addr = READ_ONCE(((unsigned long *)frame)[1]);
		if (__kernel_text_address(addr) && !consume_entry(cookie, addr))
			return;

		if (next & 1) {
			/*
			 * copy_thread() encodes the task's initial pt_regs in
			 * the saved frame pointer, which lets the walk stop at
			 * the entry frame. A user task has no guest-kernel
			 * caller below it; a kernel thread's regs hold no
			 * return address.
			 */
			struct pt_regs *regs = (struct pt_regs *)(next & ~1UL);

			if ((unsigned long)regs < low ||
			    (unsigned long)regs > high - sizeof(*regs) ||
			    user_mode(regs))
				return;
			addr = READ_ONCE(regs->ip);
			if (__kernel_text_address(addr))
				consume_entry(cookie, addr);
			return;
		}

		/* Callers always live at higher addresses than their callees. */
		if (next <= frame)
			return;
		frame = next;
	}
}

void arch_stack_walk(stack_trace_consume_fn consume_entry, void *cookie,
		     struct task_struct *task, struct pt_regs *regs)
{
	unsigned long frame;

	if (regs) {
		if (!consume_entry(cookie, regs->ip))
			return;
		if (user_mode(regs))
			return;
	}

	if (!task)
		task = current;

	if (regs)
		frame = regs->bp;
	else if (task == current)
		frame = (unsigned long)__builtin_frame_address(0);
	else
		frame = (unsigned long)&((struct inactive_task_frame *)task->thread.sp)->bp;

	walk_stack_frames(task, frame, consume_entry, cookie);
}

static bool wchan_consume_entry(void *cookie, unsigned long addr)
{
	unsigned long *wchan = cookie;

	if (in_sched_functions(addr))
		return true;
	*wchan = addr;
	return false;
}

unsigned long __get_wchan(struct task_struct *p)
{
	unsigned long wchan = 0;

	if (!try_get_task_stack(p))
		return 0;
	arch_stack_walk(wchan_consume_entry, &wchan, p, NULL);
	put_task_stack(p);

	return wchan;
}

struct trace_print {
	const char *loglvl;
	unsigned int count;
};

static bool print_trace_entry(void *cookie, unsigned long addr)
{
	struct trace_print *trace = cookie;

	printk("%s #%02u [<%016lx>] %pS\n", trace->loglvl, trace->count++,
	       addr, (void *)addr);
	return true;
}

/*
 * show_stack() may be handed a raw stack pointer instead of a frame; report
 * every kernel text address in the stack range above it.
 */
static void show_stack_scan(struct task_struct *task, unsigned long *sp,
			    const char *loglvl)
{
	struct trace_print trace = { .loglvl = loglvl };
	unsigned long low = (unsigned long)task_stack_page(task);
	unsigned long high = task_stack_top(task);
	unsigned long *slot;

	slot = (unsigned long *)ALIGN((unsigned long)sp, sizeof(unsigned long));
	if ((unsigned long)slot < low)
		slot = (unsigned long *)low;
	for (; (unsigned long)slot < high; slot++) {
		unsigned long addr = READ_ONCE(*slot);

		if (__kernel_text_address(addr))
			print_trace_entry(&trace, addr);
	}
}

void show_stack(struct task_struct *task, unsigned long *sp, const char *loglvl)
{
	struct trace_print trace = { .loglvl = loglvl };

	if (!task)
		task = current;

	printk("%sCall Trace:\n", loglvl);

	if (sp) {
		show_stack_scan(task, sp, loglvl);
	} else if (task == current) {
		walk_stack_frames(task, (unsigned long)__builtin_frame_address(0),
				  print_trace_entry, &trace);
	} else {
		walk_stack_frames(task,
				  (unsigned long)&((struct inactive_task_frame *)task->thread.sp)->bp,
				  print_trace_entry, &trace);
	}
}

static void show_register_set(struct pt_regs *regs, const char *loglvl)
{
	unsigned long fsbase, gsbase;

	/*
	 * FS and GS bases are task state: the application bases the switcher
	 * loads. They are the only segment state the guest keeps.
	 */
	fsbase = current->thread.fsbase;
	gsbase = current->thread.gsbase;

	printk("%sRIP: %pS\n", loglvl, (void *)regs->ip);
	printk("%sRSP: %016llx EFLAGS: %08x user=%u", loglvl, regs->sp,
	       regs->eflags, (unsigned int)user_mode(regs));
	if (regs->orig_ax != -1)
		pr_cont(" ORIG_RAX: %016llx\n", regs->orig_ax);
	else
		pr_cont("\n");

	printk("%sRAX: %016llx RBX: %016llx RCX: %016llx\n",
	       loglvl, regs->ax, regs->bx, regs->cx);
	printk("%sRDX: %016llx RSI: %016llx RDI: %016llx\n",
	       loglvl, regs->dx, regs->si, regs->di);
	printk("%sRBP: %016llx R08: %016llx R09: %016llx\n",
	       loglvl, regs->bp, regs->r8, regs->r9);
	printk("%sR10: %016llx R11: %016llx R12: %016llx\n",
	       loglvl, regs->r10, regs->r11, regs->r12);
	printk("%sR13: %016llx R14: %016llx R15: %016llx\n",
	       loglvl, regs->r13, regs->r14, regs->r15);
	printk("%sFS:  %016lx GS:  %016lx\n", loglvl, fsbase, gsbase);
}

void show_regs(struct pt_regs *regs)
{
	struct trace_print trace = { .loglvl = KERN_DEFAULT };

	show_regs_print_info(KERN_DEFAULT);
	show_register_set(regs, KERN_DEFAULT);

	if (user_mode(regs))
		return;

	printk("%sCall Trace:\n", KERN_DEFAULT);
	if (__kernel_text_address(regs->ip))
		print_trace_entry(&trace, regs->ip);
	walk_stack_frames(current, regs->bp, print_trace_entry, &trace);
}
