/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ASM_X86_ENTRY_COMMON_H
#define _ASM_X86_ENTRY_COMMON_H

#include <asm/fpu.h>
#include <asm/processor.h>
#include <asm/host_entry.h>

#include <linux/sched/task_stack.h>

static __always_inline bool on_thread_stack(void)
{
	unsigned long stack_pointer = (unsigned long)&stack_pointer;
	unsigned long base = (unsigned long)task_stack_page(current);

	return stack_pointer - base < THREAD_SIZE;
}

#endif
