#define pr_fmt(fmt) "process: " fmt

#include <linux/entry-common.h>
#include <linux/irqflags.h>
#include <linux/sched.h>
#include <linux/ptrace.h>
#include <linux/module.h>
#include <linux/mm_types.h>
#include <linux/pagemap.h>
#include <linux/gfp.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/prctl.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/uaccess.h>
#include <linux/idr.h>
#include <linux/slab.h>
#include <asm/syscalls.h>
#include <asm/aspace.h>
#include <asm/local_return.h>
#include <asm/rewrite.h>
#include <asm/mpk_uaccess.h>
#include <asm/current.h>
#include <asm/mmu.h>
#include <asm/smp.h>
#include <asm/x86/ptrace.h>
#include <asm/x86/switch_to.h>
#include <asm/x86/fpu.h>
#include <asm/x86/uintr.h>
#include <asm/x86/cpuid.h>
#include <asm/x86/processor.h>
#include <asm/x86/syscall.h>
#include <asm/xol.h>
#include <asm/ioport.h>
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
	.uintr_stack_top = (unsigned long)init_stack + (THREAD_SIZE / 2),
	.preempt_count = INIT_PREEMPT_COUNT,
	.current_proc_key = 0,
	.in_kernel = true,
};
EXPORT_PER_CPU_SYMBOL(tls_pcpu);

static inline int task_proc_key(const struct task_struct *task)
{
	struct mm_struct *mm = task->mm;
	return mm ? mm->context.proc_key : 0;
}

/* PR_SET_TSC applies to the Linux thread; gFlux task state is tracked separately. */
DEFINE_PER_CPU(bool, gflux_host_tsc_disabled);

static long gflux_host_set_tsc_mode(unsigned int val)
{
	long ret = host_syscall(__NR_prctl, PR_SET_TSC, val, 0, 0, 0, 0);

	if (!ret)
		this_cpu_write(gflux_host_tsc_disabled,
			       val == PR_TSC_SIGSEGV);
	return ret;
}

bool gflux_tsc_enter_kernel_mode(void)
{
	bool restore = this_cpu_read(gflux_host_tsc_disabled);

	if (restore)
		gflux_host_set_tsc_mode(PR_TSC_ENABLE);
	return restore;
}

void gflux_tsc_restore_user_mode(bool restore)
{
	if (restore)
		gflux_host_set_tsc_mode(PR_TSC_SIGSEGV);
}

void disable_TSC(void)
{
	set_thread_flag(TIF_NOTSC);
}

void enable_TSC(void)
{
	clear_thread_flag(TIF_NOTSC);
	gflux_host_set_tsc_mode(PR_TSC_ENABLE);
}

int get_tsc_mode(unsigned long adr)
{
	unsigned int val;

	if (test_thread_flag(TIF_NOTSC))
		val = PR_TSC_SIGSEGV;
	else
		val = PR_TSC_ENABLE;

	return put_user(val, (unsigned int __user *)adr);
}

int set_tsc_mode(unsigned int val)
{
	if (val == PR_TSC_SIGSEGV) {
		disable_TSC();
	} else if (val == PR_TSC_ENABLE) {
		enable_TSC();
	} else {
		return -EINVAL;
	}

	return 0;
}

int copy_fpstate(struct task_struct *p)
{
	struct xregs_state *child_xstate = task_xstate(p);
	struct xregs_state *current_xstate = task_xstate(current);

	/* Eager entry saves must survive fork's host calls and scheduling. */
	if (!test_thread_flag(TIF_NEED_FPU_LOAD)) {
		save_xstate_full(current_xstate);
		set_thread_flag(TIF_NEED_FPU_LOAD);
	}
	memcpy(child_xstate, current_xstate, gflux_xstate_copy_size);
	set_tsk_thread_flag(p, TIF_NEED_FPU_LOAD);
	return 0;
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	memcpy(dst, src, arch_task_struct_size);
	dst->thread.return_state = NULL;
#ifdef CONFIG_GFLUX_MPK
	dst->thread.xol = NULL;
	if (unlikely(src->thread.io_bitmap))
		gflux_io_bitmap_share(dst);
#endif
	return 0;
}

void arch_release_task_struct(struct task_struct *tsk)
{
	gflux_return_release(tsk);
	gflux_xol_release(tsk);
#ifdef CONFIG_GFLUX_MPK
	if (unlikely(tsk->thread.io_bitmap))
		gflux_io_bitmap_exit(tsk);
#endif
}

int gflux_init_host_mm(struct mm_struct *mm, bool for_fork)
{
	/* init_new_context already allocated the child's independent r0 root. */
	return mm->context.aspace_handle ? 0 : -EINVAL;
}

void gflux_release_host_mm(struct mm_struct *mm)
{
	gflux_aspace_release(mm);
}

int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;
	int ret;

	mm->task_size = TASK_SIZE;
	WARN_ON(mm == &init_mm);
	ctx->proc_key = 0;
	mutex_init(&ctx->return_mutex);
	ctx->return_slots = NULL;
	mutex_init(&ctx->host_rewrite_mutex);
	mutex_init(&ctx->host_rewrite_state_mutex);
	seqlock_init(&ctx->host_rewrite_range_lock);
	ctx->host_rewrite_start = 0;
	ctx->host_rewrite_end = 0;
	/* PID 1's first ELF exec starts from a kernel task, not TIF_USER. */
	/* A failed allocation below must never release a handle copied by fork. */
	ctx->aspace_handle = 0;
	ctx->rewrite_state = NULL;
	ctx->rewrite_owner = NULL;
	ctx->exec_fork_source = NULL;
	ctx->exec_publish = false;
	ctx->uaccess_srcu = NULL;
	ret = gflux_uaccess_init(mm);
	if (ret)
		return ret;
	ctx->return_slots = kmalloc(sizeof(*ctx->return_slots), GFP_KERNEL);
	if (!ctx->return_slots) {
		gflux_uaccess_destroy(mm);
		return -ENOMEM;
	}
	ida_init(ctx->return_slots);
	ret = gflux_aspace_init(mm);
	if (ret) {
		kfree(ctx->return_slots);
		ctx->return_slots = NULL;
		gflux_uaccess_destroy(mm);
	}
	return ret;
	if (!test_tsk_thread_flag(tsk, TIF_USER))
		return 0;

	/* Fork copies its host mm later, inside dup_mmap's gFlux write locks. */
	if (tsk == current) {
		ret = gflux_init_host_mm(mm, false);
		if (ret)
			return ret;
	}
	return 0;
}

void destroy_context(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;

	/* Normally retired by exit_mmap; this also covers later mm_init failure. */
	gflux_uaccess_destroy(mm);
	gflux_rewrite_destroy(mm);
	gflux_release_host_mm(mm);
	ida_destroy(ctx->return_slots);
	kfree(ctx->return_slots);
	mutex_destroy(&ctx->return_mutex);
	mutex_destroy(&ctx->host_rewrite_state_mutex);
	mutex_destroy(&ctx->host_rewrite_mutex);
}

#define GFLUX_UINTR_RETURN_PREFAULT_SIZE \
	(128 + sizeof(unsigned long) + 160 + \
	 4 * sizeof(unsigned long) + 15)

int copy_thread(struct task_struct *p, const struct kernel_clone_args *args)
{
	unsigned long clone_flags = args->flags;
	unsigned long sp = args->stack;
	unsigned long tls = args->tls;
	struct pt_regs *regs;
	struct fork_frame *fork_frame;
	struct inactive_task_frame *frame;

#ifdef CONFIG_GFLUX_MPK
	p->thread.mpk_uaccess_depth = 0;
#endif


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
	/*
	 * Fork-family syscalls always build their complete user frame in the fixed
	 * task-top slot. current->thread.regs may transiently name a lower-half
	 * UINTR frame and must not become the child's persistent return context.
	 */
	memcpy(regs, task_sys_regs(current), sizeof(struct pt_regs));
	regs->ax = 0;
	if (sp)
		regs->sp = sp;

	/*
	 * A CLONE_VM child can receive its first UINTR before it has touched the
	 * stack supplied to clone().  Materialize that stack while the parent is
	 * still in ordinary gFlux kernel context, rather than later from a host
	 * POSIX fault frame whose captured UIF must remain clear until
	 * rt_sigreturn.
	 *
	 * The deepest return boundary starts 128 bytes below the child RSP for
	 * the SysV red zone, consumes one flags word, then needs the 160-byte
	 * UISTACKADJUST and the four-qword hardware frame.  The safe helper walks
	 * the gFlux MM directly, so it may sleep here without suspending a host
	 * signal transaction; the set_ptes hook installs the matching host alias.
	 *
	 * Keep this best-effort.  Native clone does not eagerly reject an invalid
	 * child stack, and the eventual access must retain that behavior.
	 */
	sp = regs->sp;
	if ((clone_flags & CLONE_VM) &&
	    sp >= GFLUX_UINTR_RETURN_PREFAULT_SIZE)
		(void)fault_in_safe_writeable(
			(char __user *)(sp - GFLUX_UINTR_RETURN_PREFAULT_SIZE),
			GFLUX_UINTR_RETURN_PREFAULT_SIZE);


	if (clone_flags & CLONE_SETTLS)
		p->thread.fsbase = tls;

	return gflux_return_alloc(p);
}

void flush_thread(void)
{
	gflux_return_release(current);
	gflux_xol_release(current);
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

/* exec_mmap publishes the new LibOS mm with interrupts disabled. */
void activate_mm(struct mm_struct *prev, struct mm_struct *next)
{
	BUG_ON(gflux_aspace_switch(next));
}

void __switch_mm(struct task_struct *prev, struct task_struct *next)
{
	/* No hidden lazy-root lifetime beyond Linux's mm_count. */
	BUG_ON(gflux_aspace_switch(next->mm));
}

__no_kmsan_checks struct task_struct *__switch_to(struct task_struct *prev_p,
						  struct task_struct *next_p)
{
	WARN_ON(current != prev_p);

	raw_cpu_write(tls_pcpu.current_task, next_p);
	raw_cpu_write(tls_pcpu.stack_top, task_stack_top(next_p));
	raw_cpu_write(tls_pcpu.uintr_stack_top, uintr_stack_top(next_p));

	__switch_mm(prev_p, next_p);

	/*
	 * Resume kernel/Env C code with usable TLS. TIF_USER also marks the Env
	 * bootstrap; only the application exit hook installs a zero user FSBASE.
	 */
	if (next_p->thread.fsbase)
		wrfsbase(next_p->thread.fsbase);
	else
		wrfsbase(0);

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

void arch_cpu_idle_enter(void)
{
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
		ret = put_user(current->thread.fsbase,
			       (unsigned long __user *)arg2);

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
