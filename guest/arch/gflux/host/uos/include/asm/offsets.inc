/* SPDX-License-Identifier: GPL-2.0 */
	OFFSET(BOOT_cpu_id, gflux_boot_info, cpu_id);
	OFFSET(TASK_thread_sp, task_struct, thread.sp);
	OFFSET(TASK_thread_regs, task_struct, thread.regs);

	OFFSET(PCPU_current_task, tls_pcpu, current_task);
	OFFSET(PCPU_stack_top, tls_pcpu, stack_top);
	OFFSET(PCPU_preempt_count, tls_pcpu, preempt_count);
	OFFSET(PCPU_cpu_number, tls_pcpu, cpu_number);
	OFFSET(PCPU_in_kernel, tls_pcpu, in_kernel);
	OFFSET(PCPU_thread_state, tls_pcpu, thread_state);
	OFFSET(PCPU_irq_enabled, tls_pcpu, irq_enabled);

	DEFINE(REGS_SIZE, sizeof(struct pt_regs));
	OFFSET(ST_kernel_fsbase, gflux_thread_state, kernel_fsbase);
	OFFSET(ST_kernel_gsbase, gflux_thread_state, kernel_gsbase);
