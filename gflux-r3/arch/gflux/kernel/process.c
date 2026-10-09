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
#include <asm/exec_image.h>
#include <asm/aspace.h>
#include <asm/return.h>
#include <asm/rewrite.h>
#include <asm/uaccess_guard.h>
#include <asm/current.h>
#include <asm/mmu.h>
#include <asm/mm_probe.h>
#include <asm/smp.h>
#include <asm/ptrace.h>
#include <asm/switch_to.h>
#include <asm/fpu.h>
#include <asm/fpu/sched.h>
#include <asm/irq.h>
#include <asm/cpuid.h>
#include <asm/processor.h>
#include <asm/syscall.h>
#include <asm/xol.h>
#include <asm/ioport.h>

#include <uapi/asm/prctl.h>
#include <uapi/gflux/exec_image.h>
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
	.irq_stack_top = (unsigned long)init_stack + (THREAD_SIZE / 2),
	.preempt_count = INIT_PREEMPT_COUNT,
	.in_kernel = true,
};
EXPORT_PER_CPU_SYMBOL(tls_pcpu);

/* R3 and App share CPL3; CR4.TSD cannot isolate only the App domain.
 * Until R0 has an explicit task-domain implementation, do not claim success.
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
	dst->thread.return_state = NULL;
#ifdef CONFIG_GFLUX_MPK
	dst->thread.xol = NULL;
	dst->thread.kernel_pkey_retry = false;
#endif
	return 0;
}

void arch_release_task_struct(struct task_struct *tsk)
{
	gflux_return_release(tsk);
	gflux_xol_release(tsk);
#ifdef CONFIG_GFLUX_MPK
#endif
}

void exit_thread(struct task_struct *task)
{
	/* do_exit has dropped mm_users and cannot return to App. Retire only
	 * this task's App return operands now, rather than pinning the R0 root
	 * until task_struct's RCU callback. Kernel IRQ/fault returns use the
	 * permanent per-CPU record, not this alias. Failed-fork children also
	 * reach this hook before ever becoming runnable.
	 */
	if (task == current) {
		unsigned long flags;

		local_irq_save(flags);
		gflux_return_invalidate();
		local_irq_restore(flags);
	}
	/* Overflow storage still fences its alias before freeing it. Inline
	 * storage does not change the header PTE; both keep mm_count through
	 * retirement. The exiting CPU's borrowed active_mm has
	 * its own reference until the scheduler switches away. Final task
	 * release remains an idempotent fallback for other cleanup paths.
	 */
	gflux_return_release(task);
}

int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;
	int ret;
	u64 stamp;

	mm->task_size = TASK_SIZE;
	WARN_ON(mm == &init_mm);
	mutex_init(&ctx->return_mutex);
	ctx->return_slots = NULL;
	ctx->runtime_header = NULL;
	mutex_init(&ctx->rewrite_mutex);
	mutex_init(&ctx->rewrite_state_mutex);
	seqlock_init(&ctx->rewrite_range_lock);
	ctx->rewrite_start = 0;
	ctx->rewrite_end = 0;
	/* PID 1's first ELF exec starts from a kernel task, not TIF_USER. */
	/* A failed allocation below must never release a handle copied by fork. */
	ctx->aspace_handle = 0;
	ctx->rewrite_state = NULL;
	ctx->rewrite_owner = NULL;
	ctx->exec_fork_source = NULL;
	ctx->exec_publish = NULL;
	/* dup_mm copies this context before acquiring the rewrite transaction
	 * lock. A concurrent publisher's temporary quarantine is not inherited.
	 */
	ctx->rewrite_quarantined = false;
	ctx->uaccess_srcu = NULL;
	stamp = gflux_mm_probe_begin();
	ret = gflux_uaccess_init(mm);
	gflux_mm_probe_end(GFLUX_MM_FORK_UACCESS, stamp);
	if (ret)
		return ret;
	ctx->return_slots = kmalloc(sizeof(*ctx->return_slots), GFP_KERNEL);
	if (!ctx->return_slots) {
		gflux_uaccess_destroy(mm);
		return -ENOMEM;
	}
	ida_init(ctx->return_slots);
	stamp = gflux_mm_probe_begin();
	ret = gflux_aspace_init(mm);
	gflux_mm_probe_end(GFLUX_MM_FORK_REGISTER, stamp);
	if (ret) {
		kfree(ctx->return_slots);
		ctx->return_slots = NULL;
		gflux_uaccess_destroy(mm);
	}
	return ret;
}

void destroy_context(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;

	/* Normally retired by exit_mmap; this also covers later mm_init failure. */
	gflux_uaccess_destroy(mm);
	gflux_rewrite_destroy(mm);
	gflux_aspace_release(mm);
	if (ctx->runtime_header)
		put_page(ctx->runtime_header);
	ida_destroy(ctx->return_slots);
	kfree(ctx->return_slots);
	mutex_destroy(&ctx->return_mutex);
	mutex_destroy(&ctx->rewrite_state_mutex);
	mutex_destroy(&ctx->rewrite_mutex);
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
	/* TLS is App input, unlike the prepared return record consumed by R0.
	 * Match ARCH_SET_FS before publishing it to the scheduler/WRFSBASE.
	 */
	if ((clone_flags & CLONE_SETTLS) && tls >= TASK_SIZE)
		return -EPERM;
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

/* exec_mmap publishes the new LibOS mm with interrupts disabled. */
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
	gflux_return_invalidate();

	raw_cpu_write(tls_pcpu.current_task, next_p);
	raw_cpu_write(tls_pcpu.stack_top, task_stack_top(next_p));
	raw_cpu_write(tls_pcpu.irq_stack_top, irq_stack_top(next_p));

	/* The scheduler has already switched or transferred active_mm.
	 * Kernel threads keep that borrowed root; do not replace it here.
	 */

	/* Restore task-owned TLS; application exit reasserts it after entry work. */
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

void arch_cpu_idle(void)
{
	/* Keep software IRQs masked until the generic idle path reenables them.
	 * R0 atomically waits for hardware IRQs and retains their pending state.
	 */
	if (gflux_r0_syscall2(GFLUX_R0_SYSCALL_CPU_IDLE, 0, 0))
		__builtin_trap();
}

SYSCALL_DEFINE2(arch_prctl, int, option, unsigned long, arg2)
{
	int ret = 0;

	switch (option) {
	case ARCH_GFLUX_IMMUTABLE_EXEC:
		return gflux_exec_image_register(arg2);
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
