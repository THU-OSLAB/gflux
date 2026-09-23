#ifndef _ASM_GFLUX_PROCESSOR_H
#define _ASM_GFLUX_PROCESSOR_H

#ifdef CONFIG_X86_64
#include <asm/x86/processor.h>
#else
#error "Only x86_64 is supported"
#endif

struct mm_struct;
#ifdef CONFIG_GFLUX_MPK
#define ARCH_EXEC_ENV "LD_BIND_NOW=1"
#endif


/*
 * Default System Memory Map on gFlux
 *
 * We assume no memory region overlaps with mapped regions of
 * the address space. Data and code sections are located out of
 * the directly mapped memory.
 *
 * 0x0000_0000_0000 .. 0x6000_0000_0000: application (PGD slots 0..191)
 * 0x6800_0000_0000 .. 0x7000_0000_0000: vmalloc/modules
 * 0x7000_0000_0000 + physical: R3 image and leased RAM
 * The upper canonical half is reserved for supervisor-only R0 mappings.
 */

#define TASK_SIZE 			0x600000000000
#define TASK_UNMAPPED_BASE 	0x2ff000000000
#define STACK_TOP 			0x400000000000
#define STACK_TOP_MAX 		STACK_TOP

#define KERNEL_UNMAPPED_BASE 	0x680000000000UL
#define VMALLOC_START 		0x680000000000UL
#define PKMAP_BASE 			(((VMALLOC_START - 2 * PAGE_SIZE) - LAST_PKMAP * PAGE_SIZE) & PMD_MASK)
#define VMALLOC_END			0x700000000000UL
#define MODULES_VADDR		VMALLOC_START
#define MODULES_END			VMALLOC_END
#define MODULES_LEN			(MODULES_VADDR - MODULES_END)


void start_thread(struct pt_regs *regs, unsigned long new_ip,
		  unsigned long new_sp);

/* Native user entries save a task-owned frame. Kernel threads may have no
 * user frame; do not report a fabricated zero PC for a live user syscall.
 */
static inline unsigned long gflux_saved_ip(const struct pt_regs *regs)
{
	return regs ? regs->ip : 0;
}

static inline unsigned long gflux_saved_sp(const struct pt_regs *regs)
{
	return regs ? regs->sp : 0;
}

#define KSTK_EIP(tsk) gflux_saved_ip(READ_ONCE(task_pt_regs(tsk)))
#define KSTK_ESP(tsk) gflux_saved_sp(READ_ONCE(task_pt_regs(tsk)))

#endif
