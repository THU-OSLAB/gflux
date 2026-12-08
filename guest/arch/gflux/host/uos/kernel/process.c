#define pr_fmt(fmt) "process: " fmt

#include <linux/entry-common.h>
#include <linux/gfp.h>
#include <linux/idr.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/mm_types.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pagemap.h>
#include <linux/prctl.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <asm/aspace.h>
#include <asm/cpuid.h>
#include <asm/current.h>
#include <asm/fpu.h>
#include <asm/fpu/sched.h>
#include <asm/irq.h>
#include <asm/mmu.h>
#include <asm/processor.h>
#include <asm/ptrace.h>
#include <asm/smp.h>
#include <asm/switch_to.h>
#include <asm/syscall.h>
#include <asm/syscalls.h>

#include <uapi/asm/prctl.h>
#include <uapi/asm/unistd_64.h>

#ifdef CONFIG_DEBUG_PROC_SWITCH
#define dbg_create(p) pr_info("create process %d\n", p)
#define dbg_switch(from, to) pr_info("switch from %d to %d\n", from, to)
#define dbg_exit(p) pr_info("exit process %d\n", p)
#else
#define dbg_create(p)
#define dbg_switch(from, to)
#define dbg_exit(p)
#endif

DEFINE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu) = {
	.current_task = &init_task,
	.stack_top = (unsigned long)init_stack + THREAD_SIZE
		- PAGE_SIZE
		,
	.preempt_count = INIT_PREEMPT_COUNT,
	.in_kernel = true,
};
EXPORT_PER_CPU_SYMBOL(tls_pcpu);

/* The guest and App share CPL3; CR4.TSD cannot isolate only the App domain.
 * Until host has an explicit task-domain implementation, do not claim success.
 */
int get_tsc_mode(unsigned long adr)
{
	return put_user(PR_TSC_ENABLE, (unsigned int __user *)adr);
}

int set_tsc_mode(unsigned int val)
{
	if (val == PR_TSC_ENABLE)
		return 0;
	return val == PR_TSC_SIGSEGV ? -EOPNOTSUPP : -EINVAL;
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	memcpy(dst, src, arch_task_struct_size);
	return 0;
}

/* The arch hook Linux expects. gflux keeps xstate in the task stack and has
 * no I/O bitmap, vm86 state or shadow stack, so nothing task-owned survives
 * the task itself.
 */
void exit_thread(struct task_struct *tsk)
{
}

int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;
	int ret;

	mm->task_size = TASK_SIZE;
	WARN_ON(mm == &init_mm);
	/* PID 1's first ELF exec starts from a kernel task, not TIF_USER. */
	/* A failed allocation below must never release a handle copied by fork. */
	ctx->aspace_handle = 0;
	ret = gflux_aspace_init(mm);
	return ret;
}

void destroy_context(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;

	/* Normally retired by exit_mmap; this also covers later mm_init failure. */
	gflux_aspace_release(mm);
}

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	unsigned long clone_flags = args->flags;
	unsigned long sp = args->stack;
	unsigned long tls = args->tls;
	struct pt_regs *regs;
	struct fork_frame *fork_frame;
	struct inactive_task_frame *frame;

	regs = p->thread.regs = task_sys_regs(p);
	fork_frame = container_of(regs, struct fork_frame, regs);
	frame = &fork_frame->frame;
	frame->bp = encode_frame_pointer(regs);
	frame->ret_addr = (unsigned long)ret_from_fork_asm;
	p->thread.sp = (unsigned long)fork_frame;

	copy_fpstate(p);

	if (likely(args->fn)) {
		if (unlikely(args->idle))
			return 0;
		memset(regs, 0, sizeof(struct pt_regs));
		kthread_frame_init(frame, args->fn, args->fn_arg);
		return 0;
	}

	frame->bx = 0;
	/* TLS is application input: match ARCH_SET_FS before publishing it to
	 * the scheduler and the switcher frame.
	 */
	if ((clone_flags & CLONE_SETTLS) && tls >= TASK_SIZE)
		return -EPERM;
	/*
	 * Fork-family syscalls always build their complete user frame in the fixed
	 * task-top slot. current->thread.regs may transiently name a lower-half
	 * IRQ entry frame and must not become the child's persistent context.
	 */
	memcpy(regs, task_sys_regs(current), sizeof(struct pt_regs));
	regs->ax = 0;
	if (sp)
		regs->sp = sp;

	/* Without CLONE_SETTLS the child keeps the parent's live FS base. */
	p->thread.fsbase = (clone_flags & CLONE_SETTLS) ? tls : rdfsbase();

	return 0;
}

void flush_thread(void)
{
	current->thread.call_fpu_discardable = false;
	current->thread.call_fp_control_saved = false;
	current->thread.fsbase = 0;
	wrfsbase(0);
	memcpy(task_xstate(current), &init_task_xstate, PAGE_SIZE);
	set_thread_flag(TIF_NEED_FPU_LOAD);
}

void start_thread(struct pt_regs *regs, unsigned long new_ip,
		  unsigned long new_sp)
{
	set_thread_flag(TIF_USER);
	current->flags &= ~PF_KTHREAD;
	memset(regs, 0, sizeof(*regs));
	regs->ip = new_ip;
	regs->sp = new_sp;
	regs->flags = X86_EFLAGS_FIXED;
	regs->umode = 1;
	regs->orig_ax = -1;
}

/* exec_mmap publishes the new guest mm with interrupts disabled. */
void activate_mm(struct mm_struct *prev, struct mm_struct *next)
{
	BUG_ON(gflux_aspace_switch(next));
}

__no_kmsan_checks struct task_struct *__switch_to(struct task_struct *prev_p,
						  struct task_struct *next_p)
{
	bool shared_call_fp;

	WARN_ON(current != prev_p);
	shared_call_fp = switch_fpu_prepare(prev_p, next_p);
	switch_fpu_finish(prev_p, next_p, shared_call_fp);

	raw_cpu_write(tls_pcpu.current_task, next_p);
	raw_cpu_write(tls_pcpu.stack_top, task_stack_top(next_p));

	/* The scheduler has already switched or transferred active_mm.
	 * Kernel threads keep that borrowed root; do not replace it here.
	 */

	/*
	 * FS holds the running task's application FS base; the switcher never
	 * switches it, and the application may change it with WRFSBASE.
	 */
	prev_p->thread.fsbase = rdfsbase();
	wrfsbase(next_p->thread.fsbase);

	return prev_p;
}

__visible void ret_from_fork(struct task_struct *prev, struct pt_regs *regs,
			     int (*fn)(void *), void *fn_arg)
{
	int ret;

	schedule_tail(prev);

	/* Is this a kernel thread? */
	if (unlikely(fn)) {
		/* kthreads managed by kthreadd will do_exit() inside kthread() */
		ret = fn(fn_arg);

		/*
		 * A kernel thread is allowed to return here after successfully
		 * calling kernel_execve().  Exit to userspace to complete the
		 * execve() syscall.
		 */
		regs->ax = 0;

		if (ret || !regs->umode)
			do_exit(ret);
	}
	syscall_exit_to_user_mode(regs);
	syscall_ret_to_user(regs);
}

SYSCALL_DEFINE2(arch_prctl, int, option, unsigned long, arg2)
{
	int ret = 0;

	switch (option) {
	case ARCH_SET_FS:
		if (arg2 >= TASK_SIZE)
			return -EPERM;
		preempt_disable();

		wrfsbase(arg2);

		current->thread.fsbase = arg2;

		preempt_enable();
		break;
	case ARCH_GET_FS:
		ret = put_user(rdfsbase(), (unsigned long __user *)arg2);

		break;
	case ARCH_SET_CPUID:
		ret = -ENODEV;
		break;
	case ARCH_GET_CPUID:
		ret = 1;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}
