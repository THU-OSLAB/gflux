#define COMPILE_OFFSETS
#ifdef CONFIG_GFLUX_HOST_LINUX
#include <linux/kbuild.h>
#include <gflux/linux/switcher.h>
#include <linux/sched.h>
#include <asm/ptrace.h>

void asm_offsets(void);

void asm_offsets(void)
{
#include <asm/offsets.inc>
}
#else
#include <linux/kbuild.h>
#include <linux/sched.h>

#include <asm/ptrace.h>

#include <gflux/uos/boot.h>
#include <gflux/uos/return.h>

void asm_offsets(void);

void asm_offsets(void)
{
	OFFSET(BOOT_cpu_id, gflux_boot_info, cpu_id);
	OFFSET(RETURN_ip, gflux_return_context, ip);
	DEFINE(RETURN_CPUS, NR_CPUS);
	OFFSET(TASK_thread_sp, task_struct, thread.sp);
	OFFSET(TASK_thread_regs, task_struct, thread.regs);

	OFFSET(PCPU_current_task, tls_pcpu, current_task);
	OFFSET(PCPU_stack_top, tls_pcpu, stack_top);
	OFFSET(PCPU_preempt_count, tls_pcpu, preempt_count);
	OFFSET(PCPU_cpu_number, tls_pcpu, cpu_number);
	OFFSET(PCPU_in_kernel, tls_pcpu, in_kernel);

	OFFSET(PCPU_irq_entry_busy, tls_pcpu, irq_entry_busy);
	OFFSET(PCPU_irq_entry, tls_pcpu, irq_entry);
	OFFSET(UENTRY_rax, gflux_irq_entry_scratch, rax);
	OFFSET(UENTRY_r10, gflux_irq_entry_scratch, r10);
	OFFSET(UENTRY_r11, gflux_irq_entry_scratch, r11);
	OFFSET(UENTRY_hw_rsp, gflux_irq_entry_scratch, hw_rsp);
	OFFSET(UENTRY_fsbase, gflux_irq_entry_scratch, fsbase);
	OFFSET(UENTRY_rsi, gflux_irq_entry_scratch, rsi);

	DEFINE(REGS_SIZE, sizeof(struct pt_regs));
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
}

#endif /* CONFIG_GFLUX_HOST_LINUX */
