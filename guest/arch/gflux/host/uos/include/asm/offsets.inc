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
	OFFSET(ST_kernel_gsbase, gflux_thread_state, kernel_gsbase);
	OFFSET(UF_R15, gflux_user_frame, r15);
	OFFSET(UF_R14, gflux_user_frame, r14);
	OFFSET(UF_R13, gflux_user_frame, r13);
	OFFSET(UF_R12, gflux_user_frame, r12);
	OFFSET(UF_BP, gflux_user_frame, bp);
	OFFSET(UF_BX, gflux_user_frame, bx);
	OFFSET(UF_R11, gflux_user_frame, r11);
	OFFSET(UF_R10, gflux_user_frame, r10);
	OFFSET(UF_R9, gflux_user_frame, r9);
	OFFSET(UF_R8, gflux_user_frame, r8);
	OFFSET(UF_CX, gflux_user_frame, cx);
	OFFSET(UF_DX, gflux_user_frame, dx);
	OFFSET(UF_SI, gflux_user_frame, si);
	OFFSET(UF_DI, gflux_user_frame, di);
	OFFSET(UF_AX, gflux_user_frame, ax);
	OFFSET(UF_ORIG_AX, gflux_user_frame, orig_ax);
	OFFSET(UF_IRQ_VECTOR, gflux_user_frame, irq_vector);
	OFFSET(UF_IP, gflux_user_frame, ip);
	OFFSET(UF_FLAGS, gflux_user_frame, flags);
	OFFSET(UF_SP, gflux_user_frame, sp);
	OFFSET(UF_GSBASE, gflux_user_frame, gsbase);
