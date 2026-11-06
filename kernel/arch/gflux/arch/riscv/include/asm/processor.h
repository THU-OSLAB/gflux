/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_FLUX_RISCV_PROCESSOR_H
#define _ASM_FLUX_RISCV_PROCESSOR_H

#include <vdso/processor.h>

#include <asm/ptrace.h>
#include <asm/current.h>
#include <asm/thread_info.h>
#include <asm/page.h>

#include <flux/layout.h>
#ifdef CONFIG_GFLUX_UPF_MM
#include <asm/upf-tlb.h>
#endif

#define TASK_SIZE FLUX_RISCV_APP_END
/* Internal syscall callers also pass native host strings above TASK_SIZE. */
#define TASK_SIZE_MAX FLUX_RISCV_HOST_END
#define TASK_UNMAPPED_BASE 0x1800000000UL
#define STACK_TOP 0x1fff000000UL
#define STACK_TOP_MAX STACK_TOP
#define VMALLOC_START FLUX_VMALLOC_START
#define VMALLOC_END FLUX_VMALLOC_END
#define MODULES_VADDR VMALLOC_START
#define MODULES_END VMALLOC_END
#define MODULES_LEN (MODULES_END - MODULES_VADDR)
#define KERNEL_UNMAPPED_BASE 0x0400000000UL
#define PKMAP_BASE (VMALLOC_START - PMD_SIZE)

struct thread_struct {
	/* switch_to saves only LP64D callee state; pt_regs owns the user image. */
	unsigned long sp;
	unsigned long ra;
	unsigned long s[12];
	unsigned long tp;
	u64 fs[12];
	u32 fcsr;

	struct pt_regs *regs;
	unsigned int mpk_uaccess_depth;
	struct flux_exec_range *exec_range;

	/* A deferred native fault resumes on this task's protected kernel stack. */
	unsigned long fault_address;
	unsigned long fault_error;
	int fault_signal;
	int fault_code;
#ifdef CONFIG_GFLUX_UPF_MM
	struct flux_upf_tlb_batch upf_tlb;
	int upf_mm_error;
#endif
};

#define task_stack_top(task) \
	((unsigned long)task_stack_page(task) + THREAD_SIZE)
#define task_sys_regs(task) ((struct pt_regs *)task_stack_top(task) - 1)
#define task_pt_regs(task) ((task)->thread.regs)
#define uintr_stack_top(task) (task_stack_top(task) - THREAD_SIZE / 2)
extern unsigned long __end_init_task[];
#define INIT_THREAD                                                            \
	{                                                                      \
		.sp = (unsigned long)__end_init_task - sizeof(struct pt_regs), \
		.regs = (struct pt_regs *)__end_init_task - 1                  \
	}
#define KSTK_EIP(task) (task_pt_regs(task)->epc)
#define KSTK_ESP(task) (task_pt_regs(task)->sp)

static inline void prepare_to_copy(struct task_struct *task)
{
}

static inline unsigned long __get_wchan(struct task_struct *task)
{
	return 0;
}

static inline int get_host_cpu_id(void)
{
	return flux_riscv_gate()->cpu;
}

void start_thread(struct pt_regs *, unsigned long, unsigned long);
void flush_thread(void);
void syscall_ret_to_user(struct pt_regs *regs) __noreturn;
struct flux_cpuinfo {
	unsigned long hwcap;
};
extern struct flux_cpuinfo boot_cpu_data;
void fill_cpuinfo(struct flux_cpuinfo *cpu);
#endif
