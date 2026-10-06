// SPDX-License-Identifier: GPL-2.0
/* Included by exception.c: test the real retry guard, without faking a CPU trap. */
#include <linux/init.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/sched/mm.h>

static int gflux_pkey_retry_worker(void *done)
{
	struct mm_struct *mm = mm_alloc();
	struct page *page = alloc_page(GFP_KERNEL);
	struct pt_regs regs = { .ip = (unsigned long)gflux_handle_exception };
	struct gflux_exception fault = {
		.vector = GFLUX_TRAP_PF,
		.error = GFLUX_PF_PRESENT | GFLUX_PF_USER | GFLUX_PF_PKEY,
	};
	unsigned long flags, error, ip, sp;
	bool saved_budget = current->thread.kernel_pkey_retry;
	bool saved_call = current->thread.call_fpu_discardable;
	bool saved_in_kernel;
	unsigned int migrated = 0;

	BUG_ON(!mm || !page);
	/* Bind a real registered mm capability. Boot's template root can have
	 * no active handle, which must not qualify for kernel fault recovery.
	 */
	kthread_use_mm(mm);
	fault.address = (unsigned long)page_address(page);
	regs.sp = (unsigned long)&regs;
	local_irq_save(flags);
	saved_in_kernel = this_cpu_read(tls_pcpu.in_kernel);
	arch_enter_from_user_mode(NULL);
	BUG_ON(!gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	/* Preparing a return still belongs to the same kernel continuation. */
	arch_exit_to_user_mode();
	BUG_ON(!current->thread.kernel_pkey_retry);
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	arch_enter_from_user_mode(NULL);
	fault.error |= GFLUX_PF_WRITE;
	BUG_ON(!gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	arch_enter_from_user_mode(NULL);
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_APP_PKRU));
	regs.umode = 1;
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	regs.umode = 0;
	error = fault.error;
	fault.error |= GFLUX_PF_INSTRUCTION;
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	fault.error = error & ~GFLUX_PF_PKEY;
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	fault.error = error;
	ip = regs.ip;
	regs.ip = (unsigned long)_etext;
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	regs.ip = ip;
	sp = regs.sp;
	regs.sp = task_stack_top(current);
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	regs.sp = sp;
	/* A matching active_mm alone is insufficient if the hardware root is
	 * temporarily the kernel template. Never relax this production guard.
	 */
	BUG_ON(gflux_aspace_switch(NULL));
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	BUG_ON(gflux_aspace_switch(mm));
	fault.address = (unsigned long)_stext;
	BUG_ON(gflux_retry_kernel_pkey_fault(&regs, &fault, GFLUX_MPK_KERNEL_PKRU));
	BUG_ON(current->thread.kernel_pkey_retry);
	current->thread.kernel_pkey_retry = true;
	current->thread.call_fpu_discardable = saved_call;
	this_cpu_write(tls_pcpu.in_kernel, saved_in_kernel);
	local_irq_restore(flags);
	schedule_timeout_uninterruptible(1);
#ifdef CONFIG_SMP
	{
		int cpu = get_cpu();
		int target = cpumask_any_but(cpu_online_mask, cpu);

		put_cpu();
		if (target < nr_cpu_ids) {
			BUG_ON(set_cpus_allowed_ptr(current, cpumask_of(target)));
			BUG_ON(raw_smp_processor_id() != target);
			migrated = 1;
		}
	}
#endif
	BUG_ON(!current->thread.kernel_pkey_retry);
	current->thread.kernel_pkey_retry = saved_budget;
	__free_page(page);
	kthread_unuse_mm(mm);
	mmput(mm);
	pr_info("gflux PKU retry guard passed: first=1 repeated_denied=1 return_tail_denied=1 next_entry=1 invalid_context=1 root_mismatch=1 scheduled=1 migrated=%u\n", migrated);
	kthread_complete_and_exit(done, 0);
}

static int __init gflux_pkey_retry_selftest(void)
{
	DECLARE_COMPLETION_ONSTACK(done);
	struct task_struct *worker = kthread_run(gflux_pkey_retry_worker, &done, "gflux-pkey");

	BUG_ON(IS_ERR(worker));
	wait_for_completion(&done);
	return 0;
}
late_initcall(gflux_pkey_retry_selftest);
