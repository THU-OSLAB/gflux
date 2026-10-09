/* SPDX-License-Identifier: GPL-2.0 */
#include <assert.h>
#include <stdio.h>
#define PAGE_SIZE 4096
#include <asm/stack_layout.h>
#include <uapi/gflux/mpk.h>
#include <uapi/gflux/context.h>
extern unsigned long irq_stack_ceiling(unsigned long top, unsigned long rsp,
				       unsigned int pkru);
int main(void)
{
	const unsigned long base = 0x700000010000UL;
	const unsigned long top = base + THREAD_SIZE - PAGE_SIZE;
	const unsigned long fresh = top - 160 - GFLUX_CONTEXT_RED_ZONE;
	assert(irq_stack_ceiling(top, base - 1, 0) == fresh);
	assert(irq_stack_ceiling(top, top, 0) == fresh);
	assert(irq_stack_ceiling(top, ~0UL, 0) == fresh);
	/* Syscall prologues leave a partially constructed canonical pt_regs. */
	for (unsigned long bytes = 8; bytes <= 160; bytes += 8)
		assert(irq_stack_ceiling(top, top - bytes, 0) == fresh);
	/* An arbitrary alignment and nested entries must preserve all live bytes. */
	for (unsigned long bytes = 161; bytes < THREAD_SIZE - PAGE_SIZE; bytes++) {
		unsigned long rsp = top - bytes;
		assert(irq_stack_ceiling(top, rsp, 0) + GFLUX_CONTEXT_RED_ZONE == rsp);
#ifdef CONFIG_GFLUX_MPK
		assert(irq_stack_ceiling(top, rsp, GFLUX_MPK_APP_PKRU) == fresh);
#endif
	}
	unsigned long outer = irq_stack_ceiling(top, top - 1024, 0) - 160 - PAGE_SIZE;
	unsigned long nested = irq_stack_ceiling(top, outer - 512, 0);
	assert(nested + GFLUX_CONTEXT_RED_ZONE <= outer - 512);
	assert(nested < outer && outer < top - 160);
	puts("gflux shared IRQ stack selection passed: partial_syscall=1 nested=1 redzone=1 app_rsp=1");
}
