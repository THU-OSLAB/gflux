/* SPDX-License-Identifier: GPL-2.0 */
	OFFSET(TASK_thread_sp, task_struct, thread.sp);
	OFFSET(TASK_thread_regs, task_struct, thread.regs);

	OFFSET(PCPU_current_task, tls_pcpu, current_task);
	OFFSET(PCPU_stack_top, tls_pcpu, stack_top);
	OFFSET(PCPU_irq_stack_top, tls_pcpu, irq_stack_top);
	OFFSET(PCPU_preempt_count, tls_pcpu, preempt_count);
	OFFSET(PCPU_cpu_number, tls_pcpu, cpu_number);
	OFFSET(PCPU_in_kernel, tls_pcpu, in_kernel);
	OFFSET(PCPU_host_fsbase, tls_pcpu, host_fsbase);


	DEFINE(REGS_SIZE, sizeof(struct pt_regs));
	OFFSET(ST_kernel_fsbase, gflux_thread_state, kernel_fsbase);
	OFFSET(ST_kernel_gsbase, gflux_thread_state, kernel_gsbase);
	OFFSET(REG_r11, pt_regs, r11);
	OFFSET(REG_r10, pt_regs, r10);
	OFFSET(REG_ax, pt_regs, ax);
	OFFSET(REG_orig_ax, pt_regs, orig_ax);
	OFFSET(REG_irq_vector, pt_regs, irq_vector);
	OFFSET(REG_ip, pt_regs, ip);
	OFFSET(REG_flags, pt_regs, flags);
	OFFSET(REG_rax, pt_regs, ax);
	OFFSET(REG_rsp, pt_regs, sp);
	OFFSET(REG_rcx, pt_regs, cx);
	OFFSET(REG_rdx, pt_regs, dx);
	OFFSET(REG_rip, pt_regs, ip);
