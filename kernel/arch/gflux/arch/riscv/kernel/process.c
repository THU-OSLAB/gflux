// SPDX-License-Identifier: GPL-2.0
#include <linux/sched.h>
#include <linux/sched/task_stack.h>
#include <linux/sched/task.h>
#include <linux/sched/mm.h>
#include <linux/entry-common.h>
#include <linux/slab.h>
#include <asm/host_mm.h>
#include <asm/host_ops.h>
#include <asm/mmu_context.h>
#include <asm/processor.h>
#include <asm/elf.h>
#include <asm/switch_to.h>
#include <asm/irqflags.h>
#include <asm/mpk_uaccess.h>
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/upf.h>
#endif

DEFINE_PER_CPU_ALIGNED(struct tls_pcpu, tls_pcpu) = {
	.current_task = &init_task,
	.stack_top = (unsigned long)init_stack + THREAD_SIZE,
	.uintr_stack_top = (unsigned long)init_stack + THREAD_SIZE / 2,
	.preempt_count = INIT_PREEMPT_COUNT,
	.in_kernel = true,
	.host_tid = -1,
};

static inline int task_proc_key(const struct task_struct *task)
{
	struct mm_struct *mm = task->mm;

	return mm ? mm->context.proc_key : 0;
}

int flux_init_host_mm(struct mm_struct *mm, bool for_fork)
{
	mm_context_t *ctx = &mm->context;
	int proc_key;

#ifdef CONFIG_GFLUX_UPF_MM
	return ctx->upf ? 0 : -EINVAL;
#endif
	if (WARN_ON_ONCE(ctx->proc_key))
		return -EINVAL;

	proc_key = flux_host_mm_copy_mm(for_fork);
	if (proc_key < 0) {
		pr_warn_ratelimited("create proc failed: err=%d\n", proc_key);
		return proc_key;
	}

	ctx->proc_key = proc_key;
	return 0;
}

void flux_release_host_mm(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;

#ifdef CONFIG_GFLUX_UPF_MM
	return;
#endif

	if (!ctx->proc_key)
		return;

	flux_host_mm_release_mm(ctx->proc_key);
	ctx->proc_key = 0;
}

int init_new_context(struct task_struct *tsk, struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;
	int ret;

	mm->task_size = TASK_SIZE;
	WARN_ON(mm == &init_mm);
#ifndef CONFIG_GFLUX_UPF_MM
	ctx->proc_key = 0;
#endif
	spin_lock_init(&ctx->exec_range_lock);
	ctx->exec_ranges = RB_ROOT;
	if (!test_tsk_thread_flag(tsk, TIF_USER))
		return 0;

	/* Fork copies its host mm later, inside dup_mmap's Flux write locks. */
	if (tsk == current) {
		ret = flux_init_host_mm(mm, false);
		if (ret)
			return ret;
	}
	return 0;
}

void destroy_context(struct mm_struct *mm)
{
	mm_context_t *ctx = &mm->context;

	flux_release_host_mm(mm);
	WARN_ON_ONCE(!RB_EMPTY_ROOT(&ctx->exec_ranges));
}

#ifdef CONFIG_GFLUX_UPF_MM
/*
 * Called with IRQs masked, immediately before exec commits current->mm.
 * A native allocation/ASID failure therefore leaves the old image intact.
  */
int flux_upf_prepare_exec_mm(struct mm_struct *mm)
{
	int from = current_proc_key();
	int to = mm->context.proc_key;
	int error;

	if (from == to)
		return 0;
	lockdep_assert_irqs_disabled();
	flux_upf_flush_lazy_mmu_mode();
	raw_cpu_write(tls_pcpu.current_proc_key, to);
	smp_mb();
	error = flux_upf_switch_space(mm, to, from);
	if (error)
		raw_cpu_write(tls_pcpu.current_proc_key, from);
	return error;
}
#endif

void activate_mm(struct mm_struct *prev, struct mm_struct *next)
{
	int from = current_proc_key();
	int to = next->context.proc_key;
#ifdef CONFIG_GFLUX_UPF_MM
	unsigned long flags;
#endif

	if (from == to)
		return;
#ifdef CONFIG_GFLUX_UPF_MM
	/*
	 * A shootdown must see the destination before this CPU can execute it.
	 * No user IPI may consume that publication while SATP is still old.
	  */
	local_irq_save(flags);
	flux_upf_flush_lazy_mmu_mode();
	raw_cpu_write(tls_pcpu.current_proc_key, to);
	smp_mb();
#endif
#ifdef CONFIG_GFLUX_UPF_MM
	BUG_ON(flux_upf_switch_space(next, to, from));
#else
	BUG_ON(flux_host_mm_switch_mm(to, from));
#endif
#ifdef CONFIG_GFLUX_UPF_MM
	local_irq_restore(flags);
#else
	raw_cpu_write(tls_pcpu.current_proc_key, to);
#endif
}

void __switch_mm(struct task_struct *prev, struct task_struct *next)
{
	int prev_proc_key = current_proc_key();
	int next_proc_key = task_proc_key(next);
	int err;

	if (likely(prev_proc_key == next_proc_key))
		return;

	/*
	 * Switch address space: -> user (kernel threads are shared in Flux Kernel).
	 * We don't use task_proc_key(prev_p) because we may switch from a kernel
	 * thread whose proc_key is the same as the next thread but in a different
	 * host mm. We only switch back to proc 0 when the previous task is exiting;
	 * release_mm() may already have been issued, but the host keeps the old
	 * proc visible until this final switch drops its last active user.
	 */
	if (test_tsk_thread_flag(next, TIF_USER)) {
		if (next_proc_key != prev_proc_key)
			goto do_switch;
	} else if (prev_proc_key != 0 &&
		   (READ_ONCE(prev->exit_state) & (EXIT_DEAD | EXIT_ZOMBIE))) {
		/* Kernel threads should run on default proc 0. */
		next_proc_key = 0;
		goto do_switch;
	}

	return;
do_switch:
#ifdef CONFIG_GFLUX_UPF_MM
	/*
	 * The scheduler already has IRQs masked. The native switch flushes
	 * locally before this CPU can use the newly published root.
	  */
	raw_cpu_write(tls_pcpu.current_proc_key, next_proc_key);
	smp_mb();
#endif
#ifdef CONFIG_GFLUX_UPF_MM
	err = flux_upf_switch_space(next->mm, next_proc_key, prev_proc_key);
#else
	err = flux_host_mm_switch_mm(next_proc_key, prev_proc_key);
#endif
	if (unlikely(err)) {
#ifdef CONFIG_GFLUX_UPF_MM
		raw_cpu_write(tls_pcpu.current_proc_key, prev_proc_key);
#endif
#ifdef CONFIG_GFLUX_UPF_MM
		/*
		 * A first scheduled fork child has not executed user code. If the
		 * native shell cannot be bound, exit it from ret_from_fork rather
		 * than executing against the parent's SATP or crashing the LibOS.
		  */
		if (next->mm &&
		    next->thread.ra == (unsigned long)ret_from_fork_asm &&
		    (err == -ENOMEM || err == -ENOSPC || err == -EAGAIN)) {
			next->thread.upf_mm_error = err;
			return;
		}
#endif
		pr_warn_ratelimited("switch_mm failed: from=%d to=%d err=%d\n",
				    prev_proc_key, next_proc_key, err);
		BUG();
	}
#ifndef CONFIG_GFLUX_UPF_MM
	else {
		/* Update current running process only on success. */
		raw_cpu_write(tls_pcpu.current_proc_key, next_proc_key);
	}
#endif
}

int arch_dup_task_struct(struct task_struct *dst, struct task_struct *src)
{
	memcpy(dst, src, sizeof(*dst));
	dst->thread.exec_range = NULL;
#ifdef CONFIG_GFLUX_UPF_MM
	/* Pending updates belong to the parent's MM operation, not the child. */
	dst->thread.upf_tlb.count = 0;
	dst->thread.upf_tlb.depth = 0;
	dst->thread.upf_tlb.ticket_count = 0;
	dst->thread.upf_tlb.ticket_head = 0;
	dst->thread.upf_mm_error = 0;
#endif
	return 0;
}

void arch_release_task_struct(struct task_struct *task)
{
}

int copy_thread(struct task_struct *task, const struct kernel_clone_args *args)
{
	struct pt_regs *regs = task->thread.regs = task_sys_regs(task);

	/* ret_from_fork_asm consumes s0/s1 as the optional kernel entry/argument. */
	task->thread.fault_signal = 0;
	memset(task->thread.s, 0, sizeof(task->thread.s));
	task->thread.ra = (unsigned long)ret_from_fork_asm;
	task->thread.sp = (unsigned long)regs;
	task->thread.s[0] = (unsigned long)args->fn;
	task->thread.s[1] = (unsigned long)args->fn_arg;
	if (args->fn) {
		task->thread.mpk_uaccess_depth = 0;
		memset(regs, 0, sizeof(*regs));
	} else {
		/* clone inherits the full user image, except its return value/SP/TLS. */
		*regs = *task_pt_regs(current);
		regs->a0 = 0;
		if (args->stack)
			regs->sp = args->stack;
		if (args->flags & CLONE_SETTLS)
			regs->tp = args->tls;
	}
	return 0;
}

void flush_thread(void)
{
	current->thread.tp = 0;
}

void start_thread(struct pt_regs *regs, unsigned long pc, unsigned long sp)
{
	set_thread_flag(TIF_USER);
	current->flags &= ~PF_KTHREAD;
	memset(regs, 0, sizeof(*regs));
	regs->epc = pc;
	regs->sp = sp;
	regs->umode = 1;
	regs->a7 = -1;
	/* URET copies UPIE into UIE; do not enable IRQs before restoring registers. */
	regs->status = FLUX_USTATUS_UPIE;
	regs->pkru = FLUX_MPK_KERNEL_PKRU;
	regs->pkprev = FLUX_MPK_APP_PKRU;
	regs->entry_phase = FLUX_GATE_RETURN;
}

struct task_struct *flux_switch_prepare(struct task_struct *prev,
					struct task_struct *next)
{
	struct tls_pcpu *pcpu = flux_current_pcpu();

	/*
	 * Drain while current still names the source task and SATP. This also
	 * prevents a task switch within the same mm from stranding tickets.
	  */
#ifdef CONFIG_GFLUX_UPF_MM
	flux_upf_flush_lazy_mmu_mode();
#endif
	/* The scheduler already owns this CPU with interrupts disabled. */
	WRITE_ONCE(pcpu->current_task, next);
	WRITE_ONCE(pcpu->stack_top, task_stack_top(next));
	WRITE_ONCE(pcpu->uintr_stack_top, uintr_stack_top(next));
	__switch_mm(prev, next);
	return prev;
}

void flux_ret_from_fork(struct task_struct *prev, int (*fn)(void *), void *arg)
{
	struct pt_regs *regs = task_pt_regs(current);
	int ret;

	schedule_tail(prev);
#ifdef CONFIG_GFLUX_UPF_MM
	if (current->thread.upf_mm_error)
		do_exit(SIGKILL);
#endif
	if (fn) {
		ret = fn(arg);
		if (ret || !regs->umode)
			do_exit(ret);
	}
	flux_mpk_uaccess_reset();
	flux_mpk_uaccess_enter();
	syscall_exit_to_user_mode(regs);
	flux_mpk_uaccess_exit();
	flux_return_user(regs);
}

void arch_cpu_idle(void)
{
	local_irq_enable();
	while (!need_resched()) {
#ifdef CONFIG_GFLUX_UPF_MM
		/* NO_HZ idle stops the timer; consume page-table requests here. */
		flux_upf_service_tlb();
#endif
		cpu_relax();
	}
}

void arch_cpu_idle_enter(void)
{
}

int flux_elf_core_copy_task_regs(struct task_struct *task, elf_gregset_t *regs)
{
	memcpy(regs, &task_pt_regs(task)->user, sizeof(*regs));
	return 1;
}
